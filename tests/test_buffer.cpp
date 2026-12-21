#include <git2.h>
#include <sodium.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/context.h"
#include "core/encryptednote.h"
#include "core/encryptionkeysource.h"
#include "test_utils.h"
#ifdef _WIN32
#include <winioctl.h>
#else
#include <sys/resource.h>

#include <csignal>
#endif
#include "test_reparse_utils.h"
#include "vxcore/vxcore.h"

// Simple base64 encoder for test purposes (RFC 4648)
static std::string test_base64_encode(const uint8_t *data, size_t size) {
  static const char *chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve(((size + 2) / 3) * 4);

  for (size_t i = 0; i < size; i += 3) {
    uint32_t triple = static_cast<uint32_t>(data[i]) << 16;
    if (i + 1 < size) triple |= static_cast<uint32_t>(data[i + 1]) << 8;
    if (i + 2 < size) triple |= static_cast<uint32_t>(data[i + 2]);

    result += chars[(triple >> 18) & 0x3F];
    result += chars[(triple >> 12) & 0x3F];
    result += (i + 1 < size) ? chars[(triple >> 6) & 0x3F] : '=';
    result += (i + 2 < size) ? chars[triple & 0x3F] : '=';
  }
  return result;
}

// Simple base64 decoder for test purposes
static std::vector<uint8_t> test_base64_decode(const std::string &encoded) {
  static const int8_t table[256] = {
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62,
      -1, -1, -1, 63, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -2, -1, -1, -1, 0,
      1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22,
      23, 24, 25, -1, -1, -1, -1, -1, -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38,
      39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1,
  };
  std::vector<uint8_t> result;
  uint32_t buffer = 0;
  int bits = 0;
  for (char c : encoded) {
    int8_t val = table[static_cast<uint8_t>(c)];
    if (val >= 0) {
      buffer = (buffer << 6) | static_cast<uint32_t>(val);
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        result.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
      }
    }
  }
  return result;
}

// Helper to create a test file
void create_test_file(const std::string &path, const std::string &content) {
  std::ofstream file(path, std::ios::binary);
  if (file.is_open()) {
    file.write(content.c_str(), content.length());
    file.close();
  }
}

// Helper to read file content
std::string read_file_content(const std::string &path) {
  std::ifstream file(utf8_to_fs_path(path), std::ios::binary | std::ios::ate);
  if (!file.is_open()) return "";

  std::streamsize size = file.tellg();
  file.seekg(0, std::ios::beg);

  std::string buffer(size, '\0');
  file.read(&buffer[0], size);
  return buffer;
}

// Snapshot names, file kinds and bytes without following symlinks.
static nlohmann::json snapshot_attachment_test_tree(const std::string &path) {
  const auto root = utf8_to_fs_path(path);
  auto snapshot = nlohmann::json::object();
  for (const auto &entry : std::filesystem::recursive_directory_iterator(root)) {
    const auto name = normalize_path(fs_path_to_utf8(entry.path().lexically_relative(root)));
    const auto status = entry.symlink_status();
    auto record = nlohmann::json::object();
    record["type"] = static_cast<int>(status.type());
    if (std::filesystem::is_regular_file(status)) {
      record["content"] = read_file_content(fs_path_to_utf8(entry.path()));
    } else if (std::filesystem::is_symlink(status)) {
      record["target"] = fs_path_to_utf8(std::filesystem::read_symlink(entry.path()));
    }
    snapshot[name] = std::move(record);
  }
  return snapshot;
}

namespace {

// Every process and encryption fixture owns a fresh temp leaf. Existing tests may
// clear their test config without deleting another ctest process's profile.
class BufferTestTempDirectory {
 public:
  BufferTestTempDirectory() {
    // Keep fixture roots as siblings: nesting the process TMP can exceed Windows
    // MAX_PATH once recycle bundles and atomic-write suffixes are appended.
    static const auto parent = std::filesystem::temp_directory_path();
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
      path_ = parent / ("vxcore_buffer_" + std::to_string(stamp) + "_" + std::to_string(attempt));
      std::error_code ec;
      if (std::filesystem::create_directory(path_, ec)) {
        owns_path_ = true;
        break;
      }
      if (ec) return;
    }
    if (owns_path_ == false) return;
#ifdef _WIN32
    const wchar_t *names[] = {L"TMP", L"TEMP", L"TMPDIR"};
    for (size_t i = 0; i < 3; ++i) {
      const wchar_t *value = _wgetenv(names[i]);
      saved_[i] = value ? value : L"";
    }
    changed_environment_ = true;
    valid_ = true;
    for (const auto *name : names) {
      if (_wputenv_s(name, path_.c_str()) != 0) valid_ = false;
    }
#else
    const char *names[] = {"TMP", "TEMP", "TMPDIR"};
    for (size_t i = 0; i < 3; ++i) {
      const char *value = std::getenv(names[i]);
      present_[i] = value != nullptr;
      saved_[i] = value ? value : "";
    }
    changed_environment_ = true;
    valid_ = true;
    for (const auto *name : names) {
      if (setenv(name, path_.c_str(), 1) != 0) valid_ = false;
    }
#endif
  }

  ~BufferTestTempDirectory() {
    if (changed_environment_) {
#ifdef _WIN32
      const wchar_t *names[] = {L"TMP", L"TEMP", L"TMPDIR"};
      for (size_t i = 0; i < 3; ++i) _wputenv_s(names[i], saved_[i].c_str());
#else
      const char *names[] = {"TMP", "TEMP", "TMPDIR"};
      for (size_t i = 0; i < 3; ++i) {
        if (present_[i])
          setenv(names[i], saved_[i].c_str(), 1);
        else
          unsetenv(names[i]);
      }
#endif
    }
    if (owns_path_) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }

  bool valid() const { return valid_; }
  const std::filesystem::path &path() const { return path_; }

 private:
  std::filesystem::path path_;
#ifdef _WIN32
  std::wstring saved_[3];
#else
  std::string saved_[3];
  bool present_[3] = {};
#endif
  bool owns_path_ = false;
  bool changed_environment_ = false;
  bool valid_ = false;
};

struct EncryptionTestString {
  char *value = nullptr;
  ~EncryptionTestString() { vxcore_string_free(value); }
};

struct EncryptionTestContext {
  VxCoreContextHandle value = nullptr;
  ~EncryptionTestContext() { vxcore_context_destroy(value); }
};

struct EncryptionTestDirectoryLink {
  std::string path;
  ~EncryptionTestDirectoryLink() {
    if (!path.empty()) vxcore_test::remove_reparse_dir(path);
  }
};

struct EncryptionFixture {
  BufferTestTempDirectory directory;
  EncryptionTestDirectoryLink link;
  EncryptionTestContext context;
  EncryptionTestString notebook_id;
  std::string path;
  VxCoreError error = VXCORE_ERR_IO;

  explicit EncryptionFixture(bool use_aliased_parent = false) {
    if (directory.valid() == false) return;
    path = get_test_path("notebook");
    if (use_aliased_parent) {
      const auto real = directory.path() / "real";
      const auto alias = directory.path() / "alias";
      std::error_code ec;
      if (!std::filesystem::create_directory(real, ec) || ec) return;
      const auto alias_utf8 = fs_path_to_utf8(alias);
      if (!vxcore_test::create_junction(fs_path_to_utf8(real), alias_utf8)) return;
      link.path = alias_utf8;
      path = fs_path_to_utf8(alias / "notebook");
    }
    error = vxcore_context_create(nullptr, &context.value);
    if (error != VXCORE_OK) return;
    error = vxcore_notebook_create(context.value, path.c_str(), "{\"name\":\"Encryption Test\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id.value);
  }

  std::string key_path() const { return path + "/vx_notebook/encryption.vne"; }
  std::string config_path() const { return path + "/vx_notebook/config.json"; }
};

const char kEncryptionPasswordBytes[] = "  PRIVATE_PASSWORD_SENTINEL_7e9d_\xC3\xA9\0suffix  ";
const std::string kEncryptionPassword(kEncryptionPasswordBytes,
                                      sizeof(kEncryptionPasswordBytes) - 1);

std::map<std::string, std::string> encryption_file_tree(const std::string &root) {
  std::map<std::string, std::string> result;
  const auto root_path = utf8_to_fs_path(root);
  for (const auto &entry : std::filesystem::recursive_directory_iterator(root_path)) {
    const auto relative = entry.path().lexically_relative(root_path).generic_u8string();
    if (entry.is_directory()) {
      result[relative + "/"] = "";
    } else {
      std::ifstream stream(entry.path(), std::ios::binary);
      result[relative] = std::string(std::istreambuf_iterator<char>(stream), {});
    }
  }
  return result;
}

nlohmann::json encryption_status(VxCoreContextHandle context, const char *notebook_id,
                                 const char *file_path = nullptr) {
  EncryptionTestString result;
  if (vxcore_encryption_get_status(context, notebook_id, file_path, &result.value) != VXCORE_OK ||
      result.value == nullptr) {
    return nullptr;
  }
  return nlohmann::json::parse(result.value, nullptr, false);
}

nlohmann::json expected_encryption_status(bool initialized, bool unlocked,
                                          const std::string &vault_id = "") {
  return {{"initialized", initialized},
          {"encryptionInitialized", false},
          {"unlocked", unlocked},
          {"encrypted", false},
          {"vaultId", vault_id}};
}

VxCoreError initialize_test_encryption(VxCoreContextHandle context, const char *notebook_id,
                                       const char *source_notebook_id = nullptr) {
  VxCoreEncryptionSetupHandle setup = nullptr;
  auto error = vxcore_encryption_prepare_notebook(context, notebook_id, source_notebook_id,
                                                  kEncryptionPassword.data(),
                                                  kEncryptionPassword.size(), &setup);
  if (error != VXCORE_OK) return error;
  return vxcore_encryption_commit_notebook(context, setup);
}

std::string encryption_key_file(const std::string &json) {
  std::string result("VNEKEY1\0", 8);
  const auto size = static_cast<uint32_t>(json.size());
  for (unsigned shift = 0; shift < 32; shift += 8) {
    result.push_back(static_cast<char>((size >> shift) & 0xff));
  }
  result += json;
  return result;
}

int assert_key_envelope(const std::string &bytes, const char *notebook_id) {
  ASSERT(bytes.size() >= 12);
  ASSERT(bytes.size() <= 4096);
  ASSERT_EQ(bytes.substr(0, 8), std::string("VNEKEY1\0", 8));
  uint32_t json_size = 0;
  for (unsigned i = 0; i < 4; ++i) {
    json_size |= static_cast<uint32_t>(static_cast<unsigned char>(bytes[8 + i])) << (i * 8);
  }
  ASSERT_EQ(bytes.size(), static_cast<size_t>(12) + json_size);
  bool duplicate = false;
  std::set<std::string> keys;
  auto json = nlohmann::json::parse(
      bytes.substr(12),
      [&](int, nlohmann::json::parse_event_t event, nlohmann::json &value) {
        if (event == nlohmann::json::parse_event_t::key) {
          if (keys.insert(value.get<std::string>()).second == false) duplicate = true;
        }
        return true;
      },
      false);
  ASSERT_FALSE(json.is_discarded());
  ASSERT_FALSE(duplicate);
  const std::set<std::string> expected = {
      "version",     "vaultId",          "notebookId",    "notebookKeyId",
      "kdf",         "opslimit",         "memlimit",      "salt",
      "masterNonce", "wrappedMasterKey", "notebookNonce", "wrappedNotebookKey"};
  ASSERT(keys == expected);
  ASSERT_EQ(json["version"], 1);
  ASSERT_EQ(json["kdf"], "argon2id13");
  ASSERT_EQ(json["opslimit"], 3);
  ASSERT_EQ(json["memlimit"], 67108864);
  ASSERT_EQ(json["notebookId"], notebook_id);
  for (const auto *key : {"vaultId", "notebookId", "notebookKeyId"}) {
    const auto uuid = json.at(key).get<std::string>();
    ASSERT_EQ(uuid.size(), static_cast<size_t>(36));
    for (size_t i = 0; i < uuid.size(); ++i) {
      if (i == 8 || i == 13 || i == 18 || i == 23)
        ASSERT_EQ(uuid[i], '-');
      else
        ASSERT((uuid[i] >= '0' && uuid[i] <= '9') || (uuid[i] >= 'a' && uuid[i] <= 'f'));
    }
  }
  const std::pair<const char *, size_t> binary_fields[] = {{"salt", 16},
                                                           {"masterNonce", 24},
                                                           {"wrappedMasterKey", 48},
                                                           {"notebookNonce", 24},
                                                           {"wrappedNotebookKey", 48}};
  for (const auto &field : binary_fields) {
    const auto encoded = json.at(field.first).get<std::string>();
    const auto decoded = test_base64_decode(encoded);
    ASSERT_EQ(decoded.size(), field.second);
    ASSERT_EQ(test_base64_encode(decoded.data(), decoded.size()), encoded);
  }
  ASSERT_EQ(bytes.find("PRIVATE_PASSWORD_SENTINEL_7e9d"), std::string::npos);
  ASSERT_EQ(
      bytes.find(test_base64_encode(reinterpret_cast<const uint8_t *>(kEncryptionPassword.data()),
                                    kEncryptionPassword.size())),
      std::string::npos);
  return 0;
}

// Independent authenticated fixtures are needed to exercise manifests that the
// current writer deliberately refuses to create. No test-only core exports.
struct EncryptionSnapshotFixture {
  std::array<std::array<unsigned char, 32>, 4> keys{};
  nlohmann::json header;
  nlohmann::json envelope;

  ~EncryptionSnapshotFixture() { sodium_memzero(keys.data(), sizeof(keys)); }

  static uint32_t little32(const std::string &bytes, size_t offset) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
      value |= static_cast<uint32_t>(static_cast<unsigned char>(bytes.at(offset + i))) << (i * 8);
    }
    return value;
  }

  static void append_integer(std::string &bytes, uint64_t value, unsigned count) {
    for (unsigned i = 0; i < count; ++i) bytes.push_back(static_cast<char>(value >> (i * 8)));
  }

  static std::string identity() {
    std::array<unsigned char, 16> bytes{};
    randombytes_buf(bytes.data(), bytes.size());
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    char hex[33];
    sodium_bin2hex(hex, sizeof(hex), bytes.data(), bytes.size());
    const std::string text(hex);
    return text.substr(0, 8) + "-" + text.substr(8, 4) + "-" + text.substr(12, 4) + "-" +
           text.substr(16, 4) + "-" + text.substr(20);
  }

  int wrap(size_t parent, size_t child, nlohmann::json &target, const char *nonce_field,
           const char *key_field, const nlohmann::json &aad_json) {
    std::array<unsigned char, 24> nonce{};
    std::array<unsigned char, 48> ciphertext{};
    randombytes_buf(nonce.data(), nonce.size());
    const auto aad = aad_json.dump();
    unsigned long long size = 0;
    ASSERT_EQ(crypto_aead_xchacha20poly1305_ietf_encrypt(
                  ciphertext.data(), &size, keys[child].data(), keys[child].size(),
                  reinterpret_cast<const unsigned char *>(aad.data()), aad.size(), nullptr,
                  nonce.data(), keys[parent].data()),
              0);
    ASSERT_EQ(size, static_cast<unsigned long long>(ciphertext.size()));
    target[nonce_field] = test_base64_encode(nonce.data(), nonce.size());
    target[key_field] = test_base64_encode(ciphertext.data(), ciphertext.size());
    return 0;
  }

  int initialize_legacy(const char *notebook_id) {
    ASSERT(sodium_init() >= 0);
    std::array<unsigned char, 16> salt{};
    randombytes_buf(salt.data(), salt.size());
    for (size_t i = 1; i < keys.size(); ++i) randombytes_buf(keys[i].data(), keys[i].size());
    ASSERT_EQ(crypto_pwhash(keys[0].data(), keys[0].size(), kEncryptionPassword.data(),
                            kEncryptionPassword.size(), salt.data(), 3, 67108864,
                            crypto_pwhash_ALG_ARGON2ID13),
              0);
    envelope = {{"version", 1},
                {"vaultId", identity()},
                {"notebookId", notebook_id},
                {"notebookKeyId", identity()},
                {"kdf", "argon2id13"},
                {"opslimit", 3},
                {"memlimit", 67108864},
                {"salt", test_base64_encode(salt.data(), salt.size())}};
    ASSERT_EQ(wrap(0, 1, envelope, "masterNonce", "wrappedMasterKey",
                   nlohmann::json::array({"vnote-master", 1, envelope["vaultId"], "argon2id13", 3,
                                          67108864, envelope["salt"]})),
              0);
    ASSERT_EQ(wrap(1, 2, envelope, "notebookNonce", "wrappedNotebookKey",
                   nlohmann::json::array({"vnote-notebook", 1, envelope["vaultId"],
                                          envelope["notebookId"], envelope["notebookKeyId"]})),
              0);
    return 0;
  }

  int make_legacy_header() {
    for (const auto *field :
         {"vaultId", "notebookId", "kdf", "opslimit", "memlimit", "salt", "masterNonce",
          "wrappedMasterKey", "notebookNonce", "wrappedNotebookKey"})
      header.erase(field);
    header["version"] = 1;
    return wrap(
        2, 3, header, "keyNonce", "wrappedNoteKey",
        nlohmann::json::array({"vnote-note-key", 1, envelope["notebookId"], header["notebookKeyId"],
                               header["documentId"], header["kind"], header["objectId"]}));
  }

  int load(const EncryptionFixture &fixture, const std::string &object, std::string &payload) {
    ASSERT_EQ(object.substr(0, 8), std::string("VNOTEE1\0", 8));
    const auto header_size = little32(object, 8);
    header = nlohmann::json::parse(object.substr(12, header_size));
    envelope = header.at("version") == 2
                   ? header
                   : nlohmann::json::parse(read_file_content(fixture.key_path()).substr(12));
    const auto salt = test_base64_decode(envelope.at("salt"));
    ASSERT_EQ(salt.size(), size_t(crypto_pwhash_SALTBYTES));
    ASSERT_EQ(crypto_pwhash(keys[0].data(), keys[0].size(), kEncryptionPassword.data(),
                            kEncryptionPassword.size(), salt.data(), 3, 67108864,
                            crypto_pwhash_ALG_ARGON2ID13),
              0);
    auto unwrap = [&](size_t wrapping, size_t output, const nlohmann::json &json,
                      const char *nonce_field, const char *key_field,
                      const nlohmann::json &aad_json) -> int {
      const auto nonce = test_base64_decode(json.at(nonce_field));
      const auto ciphertext = test_base64_decode(json.at(key_field));
      const auto aad = aad_json.dump();
      ASSERT_EQ(nonce.size(), size_t(crypto_aead_xchacha20poly1305_ietf_NPUBBYTES));
      ASSERT_EQ(ciphertext.size(), keys[output].size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
      unsigned long long size = 0;
      ASSERT_EQ(crypto_aead_xchacha20poly1305_ietf_decrypt(
                    keys[output].data(), &size, nullptr, ciphertext.data(), ciphertext.size(),
                    reinterpret_cast<const unsigned char *>(aad.data()), aad.size(), nonce.data(),
                    keys[wrapping].data()),
                0);
      ASSERT_EQ(size, static_cast<unsigned long long>(keys[output].size()));
      return 0;
    };
    ASSERT_EQ(unwrap(0, 1, envelope, "masterNonce", "wrappedMasterKey",
                     nlohmann::json::array({"vnote-master", 1, envelope["vaultId"], "argon2id13", 3,
                                            67108864, envelope["salt"]})),
              0);
    ASSERT_EQ(unwrap(1, 2, envelope, "notebookNonce", "wrappedNotebookKey",
                     nlohmann::json::array({"vnote-notebook", 1, envelope["vaultId"],
                                            envelope["notebookId"], envelope["notebookKeyId"]})),
              0);
    auto note_aad = nlohmann::json::array(
        {"vnote-note-key", header["version"], envelope["notebookId"], header["notebookKeyId"],
         header["documentId"], header["kind"], header["objectId"]});
    if (header.at("version") == 2) {
      for (const auto *field : {"vaultId", "kdf", "opslimit", "memlimit", "salt", "masterNonce",
                                "wrappedMasterKey", "notebookNonce", "wrappedNotebookKey"})
        note_aad.push_back(envelope.at(field));
    }
    ASSERT_EQ(unwrap(2, 3, header, "keyNonce", "wrappedNoteKey", note_aad), 0);
    size_t offset = 12 + header_size;
    ASSERT(object.size() >= offset + crypto_secretstream_xchacha20poly1305_HEADERBYTES + 4);
    crypto_secretstream_xchacha20poly1305_state stream;
    ASSERT_EQ(crypto_secretstream_xchacha20poly1305_init_pull(
                  &stream, reinterpret_cast<const unsigned char *>(object.data() + offset),
                  keys[3].data()),
              0);
    offset += crypto_secretstream_xchacha20poly1305_HEADERBYTES;
    const auto record_size = little32(object, offset);
    offset += 4;
    ASSERT_EQ(offset + record_size, object.size());
    const auto aad = nlohmann::json::array({"vnote-object", 1, header["kind"], header["documentId"],
                                            header["objectId"]})
                         .dump();
    payload.resize(record_size);
    unsigned long long size = 0;
    unsigned char tag = 0;
    const auto error = crypto_secretstream_xchacha20poly1305_pull(
        &stream, reinterpret_cast<unsigned char *>(payload.data()), &size, &tag,
        reinterpret_cast<const unsigned char *>(object.data() + offset), record_size,
        reinterpret_cast<const unsigned char *>(aad.data()), aad.size());
    sodium_memzero(&stream, sizeof(stream));
    ASSERT_EQ(error, 0);
    ASSERT_EQ(tag, crypto_secretstream_xchacha20poly1305_TAG_FINAL);
    payload.resize(static_cast<size_t>(size));
    return 0;
  }

  int encode(const std::string &body, const std::string &manifest, std::string &object,
             int backup_revision = -1) {
    std::string payload;
    if (backup_revision >= 0) append_integer(payload, backup_revision, 4);
    append_integer(payload, body.size(), 8);
    payload += body;
    append_integer(payload, manifest.size(), 4);
    payload += manifest;
    return encode_payload(std::move(payload), object);
  }

  int encode_payload(std::string payload, std::string &object) {
    ASSERT(payload.size() < size_t(65536));
    const auto json = header.dump();
    object.assign("VNOTEE1\0", 8);
    append_integer(object, json.size(), 4);
    object += json;
    crypto_secretstream_xchacha20poly1305_state stream;
    std::array<unsigned char, crypto_secretstream_xchacha20poly1305_HEADERBYTES> stream_header{};
    ASSERT_EQ(crypto_secretstream_xchacha20poly1305_init_push(&stream, stream_header.data(),
                                                              keys[3].data()),
              0);
    object.append(reinterpret_cast<const char *>(stream_header.data()), stream_header.size());
    const auto aad = nlohmann::json::array({"vnote-object", 1, header["kind"], header["documentId"],
                                            header["objectId"]})
                         .dump();
    std::string ciphertext(payload.size() + crypto_secretstream_xchacha20poly1305_ABYTES, '\0');
    unsigned long long size = 0;
    const auto error = crypto_secretstream_xchacha20poly1305_push(
        &stream, reinterpret_cast<unsigned char *>(ciphertext.data()), &size,
        reinterpret_cast<const unsigned char *>(payload.data()), payload.size(),
        reinterpret_cast<const unsigned char *>(aad.data()), aad.size(),
        crypto_secretstream_xchacha20poly1305_TAG_FINAL);
    sodium_memzero(&stream, sizeof(stream));
    sodium_memzero(payload.data(), payload.size());
    ASSERT_EQ(error, 0);
    ASSERT_EQ(size, static_cast<unsigned long long>(ciphertext.size()));
    append_integer(object, size, 4);
    object += ciphertext;
    return 0;
  }
};

int initialize_legacy_encryption(EncryptionFixture &fixture) {
  EncryptionSnapshotFixture codec;
  ASSERT_EQ(codec.initialize_legacy(fixture.notebook_id.value), 0);
  write_file(fixture.key_path(), encryption_key_file(codec.envelope.dump()));
  ASSERT_EQ(assert_key_envelope(read_file_content(fixture.key_path()), fixture.notebook_id.value),
            0);
  ASSERT_EQ(
      vxcore_encryption_unlock_notebook(fixture.context.value, fixture.notebook_id.value,
                                        kEncryptionPassword.data(), kEncryptionPassword.size()),
      VXCORE_OK);
  return 0;
}

// Independent legacy wrapping and secretstream encoding; no production legacy writer.
int make_legacy_note(EncryptionFixture &fixture, const std::string &path) {
  EncryptionSnapshotFixture codec;
  std::string payload, encoded;
  ASSERT_EQ(codec.load(fixture, read_file_content(path), payload), 0);
  ASSERT_EQ(codec.make_legacy_header(), 0);
  ASSERT_EQ(codec.encode_payload(std::move(payload), encoded), 0);
  write_file(path, encoded);
  return 0;
}

nlohmann::json encrypted_header(const std::string &bytes) {
  return nlohmann::json::parse(bytes.substr(12, EncryptionSnapshotFixture::little32(bytes, 8)));
}

std::string replace_encrypted_header(const std::string &bytes, const std::string &json) {
  std::string result("VNOTEE1\0", 8);
  EncryptionSnapshotFixture::append_integer(result, json.size(), 4);
  result += json;
  result += bytes.substr(12 + EncryptionSnapshotFixture::little32(bytes, 8));
  return result;
}

struct EncryptionTestGitRepository {
  git_repository *value = nullptr;
  EncryptionTestGitRepository() { git_libgit2_init(); }
  ~EncryptionTestGitRepository() {
    git_repository_free(value);
    git_libgit2_shutdown();
  }
};

int assert_binary_encryption_attributes(git_repository *repository) {
  for (const auto *file : {"note.md.vne", "vx_notebook/encryption.vne"}) {
    for (const auto *attribute : {"text", "diff", "merge"}) {
      const char *value = nullptr;
      ASSERT_EQ(git_attr_get(&value, repository, GIT_ATTR_CHECK_NO_SYSTEM, file, attribute), 0);
      ASSERT(GIT_ATTR_IS_FALSE(value));
    }
  }
  const char *eol = nullptr;
  ASSERT_EQ(git_attr_get(&eol, repository, GIT_ATTR_CHECK_NO_SYSTEM, "plain.md", "eol"), 0);
  ASSERT_NOT_NULL(eol);
  ASSERT_EQ(std::string(eol), "lf");
  return 0;
}

}  // namespace

int test_buffer_open_close() {
  std::cout << "  Running test_buffer_open_close..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_open"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_open").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Close buffer
  err = vxcore_buffer_close(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_open"));
  std::cout << "  ✓ test_buffer_open_close passed" << std::endl;
  return 0;
}

int test_buffer_get() {
  std::cout << "  Running test_buffer_get..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_get"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_get").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get buffer info
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_json);

  // Verify JSON contains expected fields
  nlohmann::json buffer_data = nlohmann::json::parse(buffer_json);
  ASSERT(buffer_data.contains("id"));
  ASSERT(buffer_data.contains("filePath"));
  ASSERT(buffer_data["filePath"] == "test.md");

  vxcore_string_free(buffer_json);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_get"));
  std::cout << "  ✓ test_buffer_get passed" << std::endl;
  return 0;
}

int test_buffer_list() {
  std::cout << "  Running test_buffer_list..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_list"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_list").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id1 = nullptr, *file_id2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test1.md", &file_id1);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_file_create(ctx, notebook_id, ".", "test2.md", &file_id2);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id1 = nullptr, *buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test1.md", &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_open(ctx, notebook_id, "test2.md", &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // List buffers
  char *list_json = nullptr;
  err = vxcore_buffer_list(ctx, &list_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(list_json);

  nlohmann::json buffer_list = nlohmann::json::parse(list_json);
  ASSERT(buffer_list.is_array());
  // Note: May have buffers from previous tests due to session persistence
  // We just check that our two buffers are present
  bool found_buffer1 = false, found_buffer2 = false;
  for (const auto &buf : buffer_list) {
    std::string id = buf["id"];
    if (id == buffer_id1) found_buffer1 = true;
    if (id == buffer_id2) found_buffer2 = true;
  }
  ASSERT(found_buffer1);
  ASSERT(found_buffer2);

  vxcore_string_free(list_json);
  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id1);
  vxcore_string_free(file_id2);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_list"));
  std::cout << "  ✓ test_buffer_list passed" << std::endl;
  return 0;
}

int test_buffer_content_raw() {
  std::cout << "  Running test_buffer_content_raw..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_content_raw"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_content_raw").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Set content using raw API
  const char *test_content = "Hello, VxCore!";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, test_content, strlen(test_content));
  ASSERT_EQ(err, VXCORE_OK);

  // Get content using raw API
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(content_ptr);
  ASSERT_EQ(content_size, strlen(test_content));

  std::string retrieved(static_cast<const char *>(content_ptr), content_size);
  ASSERT_EQ(retrieved, std::string(test_content));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_content_raw"));
  std::cout << "  ✓ test_buffer_content_raw passed" << std::endl;
  return 0;
}

int test_buffer_content_json() {
  std::cout << "  Running test_buffer_content_json..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_content_json"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_content_json").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Set content using JSON API (base64-encoded)
  const char *test_content = "JSON Content Test";
  std::string base64_content =
      test_base64_encode(reinterpret_cast<const uint8_t *>(test_content), strlen(test_content));

  nlohmann::json content_json;
  content_json["content"] = base64_content;
  std::string content_json_str = content_json.dump();

  err = vxcore_buffer_set_content(ctx, buffer_id, content_json_str.c_str());
  ASSERT_EQ(err, VXCORE_OK);

  // Get content using JSON API
  char *retrieved_json = nullptr;
  err = vxcore_buffer_get_content(ctx, buffer_id, &retrieved_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(retrieved_json);

  nlohmann::json retrieved_data = nlohmann::json::parse(retrieved_json);
  ASSERT(retrieved_data.contains("content"));
  ASSERT_EQ(retrieved_data["content"].get<std::string>(), base64_content);

  // Verify decoding back to original content
  std::vector<uint8_t> decoded = test_base64_decode(retrieved_data["content"].get<std::string>());
  std::string decoded_str(decoded.begin(), decoded.end());
  ASSERT_EQ(decoded_str, std::string(test_content));

  vxcore_string_free(retrieved_json);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_content_json"));
  std::cout << "  ✓ test_buffer_content_json passed" << std::endl;
  return 0;
}

int test_buffer_save_reload() {
  std::cout << "  Running test_buffer_save_reload..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_save_reload"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_save_reload");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Buffer Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Set content
  const char *original_content = "Original content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, original_content, strlen(original_content));
  ASSERT_EQ(err, VXCORE_OK);

  // Save to disk
  err = vxcore_buffer_save(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify file on disk
  std::string file_path = notebook_path + "/test.md";
  std::string disk_content = read_file_content(file_path);
  ASSERT_EQ(disk_content, std::string(original_content));

  // Get revision after save
  int revision_before_reload = 0;
  err = vxcore_buffer_get_revision(ctx, buffer_id, &revision_before_reload);
  ASSERT_EQ(err, VXCORE_OK);

  // Modify file on disk externally
  const char *modified_content = "Modified externally";
  create_test_file(file_path, modified_content);

  // Reload buffer
  err = vxcore_buffer_reload(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify revision incremented after reload
  int revision_after_reload = 0;
  err = vxcore_buffer_get_revision(ctx, buffer_id, &revision_after_reload);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(revision_after_reload, revision_before_reload + 1);

  // Verify reloaded content
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);

  std::string reloaded(static_cast<const char *>(content_ptr), content_size);
  ASSERT_EQ(reloaded, std::string(modified_content));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_save_reload"));
  std::cout << "  ✓ test_buffer_save_reload passed" << std::endl;
  return 0;
}

int test_buffer_deduplication() {
  std::cout << "  Running test_buffer_deduplication..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_dedup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_dedup").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer first time
  char *buffer_id1 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);

  // Open same buffer again - should return same ID
  char *buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);

  ASSERT_EQ(std::string(buffer_id1), std::string(buffer_id2));

  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_dedup"));
  std::cout << "  ✓ test_buffer_deduplication passed" << std::endl;
  return 0;
}

int test_buffer_external_file() {
  std::cout << "  Running test_buffer_external_file..." << std::endl;

  // Create external file outside any notebook
  std::string external_path = get_test_path("external_test_file.txt");
  create_test_file(external_path, "External file content");

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Open external file (notebook_id = NULL)
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, external_path.c_str(), &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Verify content
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);

  std::string content(static_cast<const char *>(content_ptr), content_size);
  ASSERT_EQ(content, "External file content");

  vxcore_string_free(buffer_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(external_path);
  std::cout << "  ✓ test_buffer_external_file passed" << std::endl;
  return 0;
}

int test_buffer_state() {
  std::cout << "  Running test_buffer_state..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_state"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_state");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Buffer Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Write initial content to disk
  std::string file_path = notebook_path + "/test.md";
  create_test_file(file_path, "Initial content");

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Initial state should be NORMAL
  VxCoreBufferState state;
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // Modify file externally and wait a bit to ensure timestamp changes
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  create_test_file(file_path, "Externally modified");

  // Check for external changes (state should change to FILE_CHANGED)
  err = vxcore_buffer_reload(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_state"));
  std::cout << "  ✓ test_buffer_state passed" << std::endl;
  return 0;
}

int test_buffer_is_modified() {
  std::cout << "  Running test_buffer_is_modified..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_modified"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_modified");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Modified Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Write initial content to disk
  std::string file_path = notebook_path + "/test.md";
  create_test_file(file_path, "Initial content");

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Load content first (triggers lazy loading)
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);

  // Initially should not be modified
  int is_modified = -1;
  err = vxcore_buffer_is_modified(ctx, buffer_id, &is_modified);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(is_modified, 0);

  // Modify content
  const char *new_content = "Modified content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, new_content, strlen(new_content));
  ASSERT_EQ(err, VXCORE_OK);

  // Should now be modified
  err = vxcore_buffer_is_modified(ctx, buffer_id, &is_modified);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(is_modified, 1);

  // Save buffer
  err = vxcore_buffer_save(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // After save, should not be modified
  err = vxcore_buffer_is_modified(ctx, buffer_id, &is_modified);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(is_modified, 0);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_modified"));
  std::cout << "  ✓ test_buffer_is_modified passed" << std::endl;
  return 0;
}

int test_buffer_get_revision() {
  std::cout << "  Running test_buffer_get_revision..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_revision"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_revision");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Revision Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Write initial content to disk
  std::string file_path = notebook_path + "/test.md";
  create_test_file(file_path, "Initial content");

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get initial revision (before content loaded)
  int revision = -1;
  err = vxcore_buffer_get_revision(ctx, buffer_id, &revision);
  ASSERT_EQ(err, VXCORE_OK);
  int initial_rev = revision;

  // Load content (triggers lazy loading)
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);

  // Set content — revision should increment
  const char *new_content = "Modified content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, new_content, strlen(new_content));
  ASSERT_EQ(err, VXCORE_OK);

  int after_set_rev = -1;
  err = vxcore_buffer_get_revision(ctx, buffer_id, &after_set_rev);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_TRUE(after_set_rev > initial_rev);

  // Save — revision should increment again
  err = vxcore_buffer_save(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  int after_save_rev = -1;
  err = vxcore_buffer_get_revision(ctx, buffer_id, &after_save_rev);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_TRUE(after_save_rev > after_set_rev);

  // Verify get_revision matches the JSON "revision" field from buffer_get
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  auto json = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(json["revision"].get<int>(), after_save_rev);
  vxcore_string_free(buffer_json);

  // Error cases
  int dummy = -1;
  err = vxcore_buffer_get_revision(ctx, "nonexistent_id", &dummy);
  ASSERT_EQ(err, VXCORE_ERR_BUFFER_NOT_FOUND);

  err = vxcore_buffer_get_revision(nullptr, buffer_id, &dummy);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_buffer_get_revision(ctx, buffer_id, nullptr);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_revision"));
  std::cout << "  ✓ test_buffer_get_revision passed" << std::endl;
  return 0;
}

int test_buffer_write_backup() {
  std::cout << "  Running test_buffer_write_backup..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_write_backup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_write_backup");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Backup Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *content = "backup test content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, content, strlen(content));
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  std::string backup_path = notebook_path + "/test.md.vswp";
  ASSERT_TRUE(std::filesystem::exists(backup_path));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_write_backup"));
  std::cout << "  ✓ test_buffer_write_backup passed" << std::endl;
  return 0;
}

int test_buffer_has_backup() {
  std::cout << "  Running test_buffer_has_backup..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_has_backup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_has_backup").c_str(),
                               "{\"name\":\"Backup Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *content = "has backup content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, content, strlen(content));
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  int has_backup = 0;
  err = vxcore_buffer_has_backup(ctx, buffer_id, &has_backup);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(has_backup, 1);

  err = vxcore_buffer_discard_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  has_backup = 1;
  err = vxcore_buffer_has_backup(ctx, buffer_id, &has_backup);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(has_backup, 0);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_has_backup"));
  std::cout << "  ✓ test_buffer_has_backup passed" << std::endl;
  return 0;
}

int test_buffer_recover_backup() {
  std::cout << "  Running test_buffer_recover_backup..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_recover_backup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_recover_backup");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Backup Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *original = "original";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, original, strlen(original));
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_save(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *backup_content = "modified for backup";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, backup_content, strlen(backup_content));
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *other_content = "some other content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, other_content, strlen(other_content));
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_recover_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  std::string file_path = notebook_path + "/test.md";
  std::string disk_content = read_file_content(file_path);
  ASSERT_EQ(disk_content, std::string(backup_content));

  std::string backup_path = file_path + ".vswp";
  ASSERT_FALSE(std::filesystem::exists(backup_path));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_recover_backup"));
  std::cout << "  ✓ test_buffer_recover_backup passed" << std::endl;
  return 0;
}

int test_buffer_discard_backup() {
  std::cout << "  Running test_buffer_discard_backup..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_discard_backup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_discard_backup").c_str(),
                               "{\"name\":\"Backup Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *content = "discard backup content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, content, strlen(content));
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  int has_backup = 0;
  err = vxcore_buffer_has_backup(ctx, buffer_id, &has_backup);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(has_backup, 1);

  err = vxcore_buffer_discard_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  has_backup = 1;
  err = vxcore_buffer_has_backup(ctx, buffer_id, &has_backup);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(has_backup, 0);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_discard_backup"));
  std::cout << "  ✓ test_buffer_discard_backup passed" << std::endl;
  return 0;
}

int test_buffer_get_backup_path() {
  std::cout << "  Running test_buffer_get_backup_path..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_get_backup_path"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_get_backup_path");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Backup Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *backup_path = nullptr;
  err = vxcore_buffer_get_backup_path(ctx, buffer_id, &backup_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(backup_path);

  std::string backup_path_str = normalize_path(backup_path);
  std::string notebook_path_str = normalize_path(notebook_path);
  ASSERT_TRUE(backup_path_str.size() >= 5 &&
              backup_path_str.substr(backup_path_str.size() - 5) == ".vswp");
  ASSERT_TRUE(backup_path_str.rfind(notebook_path_str, 0) == 0);

  vxcore_string_free(backup_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_get_backup_path"));
  std::cout << "  ✓ test_buffer_get_backup_path passed" << std::endl;
  return 0;
}

// Regression for issue #2721: a note whose path contains non-ASCII characters
// (CJK + full-width parentheses（）) must resolve/write its .vswp backup path
// without throwing "No mapping for the Unicode character exists in the target
// multi-byte code page". The bug was CleanFsPath(std::string) in
// Buffer::GetBackupFilePath, which does an ANSI-codepage narrow->path
// conversion; the throw propagated out of the save/move path and surfaced as a
// spurious "Failed to move" error that also left assets behind.
int test_buffer_backup_path_non_ascii() {
  std::cout << "  Running test_buffer_backup_path_non_ascii..." << std::endl;
  // Notebook root under a CJK + full-width（）subfolder.
  std::string base = get_test_path("test_buffer_backup_non_ascii");
  cleanup_test_dir(base);
  // "3个月临时（自动清空）" as UTF-8.
  std::string notebook_path = base +
                              "/3\xe4\xb8\xaa\xe6\x9c\x88\xe4\xb8\xb4\xe6\x97\xb6\xef\xbc\x88\xe8"
                              "\x87\xaa\xe5\x8a\xa8\xe6\xb8\x85\xe7\xa9\xba\xef\xbc\x89";

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"cn\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  // Note name "笔记.md".
  const char *note = "\xe7\xac\x94\xe8\xae\xb0.md";
  err = vxcore_file_create(ctx, notebook_id, ".", note, &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, note, &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Must NOT throw / error out on the non-ASCII path.
  char *backup_path = nullptr;
  err = vxcore_buffer_get_backup_path(ctx, buffer_id, &backup_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(backup_path);
  std::string bp = normalize_path(backup_path);
  ASSERT_TRUE(bp.size() >= 5 && bp.substr(bp.size() - 5) == ".vswp");
  // Exact expected path (locale-independent value check): <root>/<note>.vswp.
  std::string expected = normalize_path(notebook_path + "/" + note + ".vswp");
  ASSERT_TRUE(bp == expected);
  std::string backup_path_str = backup_path;
  vxcore_string_free(backup_path);

  // Set content then write the backup: exercises WriteBackup -> GetBackupFilePath
  // on the non-ASCII path too, and confirm the file physically lands at the
  // returned path.
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, "# hi\n", 5);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_TRUE(path_exists(backup_path_str));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(base);
  std::cout << "  ✓ test_buffer_backup_path_non_ascii passed" << std::endl;
  return 0;
}

int test_buffer_backup_no_content() {
  std::cout << "  Running test_buffer_backup_no_content..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_backup_no_content"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_backup_no_content").c_str(),
                               "{\"name\":\"Backup Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_INVALID_STATE);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_backup_no_content"));
  std::cout << "  ✓ test_buffer_backup_no_content passed" << std::endl;
  return 0;
}

int test_buffer_recover_no_backup() {
  std::cout << "  Running test_buffer_recover_no_backup..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_recover_no_backup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_recover_no_backup").c_str(),
                               "{\"name\":\"Backup Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_recover_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NOT_FOUND);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_recover_no_backup"));
  std::cout << "  ✓ test_buffer_recover_no_backup passed" << std::endl;
  return 0;
}

int test_buffer_discard_no_backup() {
  std::cout << "  Running test_buffer_discard_no_backup..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_discard_no_backup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_discard_no_backup").c_str(),
                               "{\"name\":\"Backup Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_discard_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_discard_no_backup"));
  std::cout << "  ✓ test_buffer_discard_no_backup passed" << std::endl;
  return 0;
}

int test_buffer_backup_format() {
  std::cout << "  Running test_buffer_backup_format..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_backup_format"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_backup_format").c_str(),
                               "{\"name\":\"Backup Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *content = "format test content";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, content, strlen(content));
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *backup_path = nullptr;
  err = vxcore_buffer_get_backup_path(ctx, buffer_id, &backup_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(backup_path);

  std::string backup_raw = read_file_content(backup_path);
  ASSERT_TRUE(backup_raw.rfind("vnotex_backup_file ", 0) == 0);
  size_t sep_pos = backup_raw.find('|');
  ASSERT_NE(sep_pos, std::string::npos);
  ASSERT_EQ(backup_raw.substr(sep_pos + 1), std::string(content));

  vxcore_string_free(backup_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_backup_format"));
  std::cout << "  ✓ test_buffer_backup_format passed" << std::endl;
  return 0;
}

int test_buffer_backup_overwrite() {
  std::cout << "  Running test_buffer_backup_overwrite..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_backup_overwrite"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_backup_overwrite");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Backup Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *first_content = "first backup";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, first_content, strlen(first_content));
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *second_content = "second backup";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, second_content, strlen(second_content));
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *backup_path = nullptr;
  err = vxcore_buffer_get_backup_path(ctx, buffer_id, &backup_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(backup_path);

  std::string backup_raw = read_file_content(backup_path);
  size_t sep_pos = backup_raw.find('|');
  ASSERT_NE(sep_pos, std::string::npos);
  ASSERT_EQ(backup_raw.substr(sep_pos + 1), std::string(second_content));

  size_t vswp_count = 0;
  for (const auto &entry : std::filesystem::directory_iterator(notebook_path)) {
    if (entry.is_regular_file() && entry.path().extension() == ".vswp") {
      ++vswp_count;
    }
  }
  ASSERT_EQ(vswp_count, 1u);

  vxcore_string_free(backup_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_backup_overwrite"));
  std::cout << "  ✓ test_buffer_backup_overwrite passed" << std::endl;
  return 0;
}

int test_buffer_notebook_close() {
  std::cout << "  Running test_buffer_notebook_close..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_nb_close"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_nb_close").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Close notebook - should close all buffers
  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Try to get closed buffer - should fail
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_ERR_BUFFER_NOT_FOUND);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_nb_close"));
  std::cout << "  ✓ test_buffer_notebook_close passed" << std::endl;
  return 0;
}

int test_buffer_persistence() {
  std::cout << "  Running test_buffer_persistence..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_persist"));

  std::string notebook_id_str;
  std::string buffer_id_str;

  // Create notebook, file, and buffer
  {
    VxCoreContextHandle ctx = nullptr;
    VxCoreError err = vxcore_context_create(nullptr, &ctx);
    ASSERT_EQ(err, VXCORE_OK);

    char *notebook_id = nullptr;
    err =
        vxcore_notebook_create(ctx, get_test_path("test_buffer_persist").c_str(),
                               "{\"name\":\"Buffer Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
    ASSERT_EQ(err, VXCORE_OK);
    notebook_id_str = std::string(notebook_id);

    char *file_id = nullptr;
    err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
    ASSERT_EQ(err, VXCORE_OK);

    char *buffer_id = nullptr;
    err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
    ASSERT_EQ(err, VXCORE_OK);
    buffer_id_str = std::string(buffer_id);

    vxcore_string_free(buffer_id);
    vxcore_string_free(file_id);
    vxcore_string_free(notebook_id);
    vxcore_context_destroy(ctx);  // Should save session config
  }

  // Reload and verify buffer persisted with same ID
  {
    VxCoreContextHandle ctx = nullptr;
    VxCoreError err = vxcore_context_create(nullptr, &ctx);
    ASSERT_EQ(err, VXCORE_OK);

    // Notebook is auto-loaded from session config during context creation.
    // Buffer ID should be preserved across sessions.
    char *buffer_json = nullptr;
    err = vxcore_buffer_get(ctx, buffer_id_str.c_str(), &buffer_json);
    ASSERT_EQ(err, VXCORE_OK);

    nlohmann::json buffer_data = nlohmann::json::parse(buffer_json);
    ASSERT(buffer_data.contains("id"));
    ASSERT_EQ(buffer_data["id"].get<std::string>(), buffer_id_str);
    ASSERT(buffer_data.contains("filePath"));
    ASSERT_EQ(buffer_data["filePath"].get<std::string>(), "test.md");
    ASSERT(buffer_data.contains("notebookId"));
    ASSERT_EQ(buffer_data["notebookId"].get<std::string>(), notebook_id_str);

    vxcore_string_free(buffer_json);
    vxcore_context_destroy(ctx);
  }

  cleanup_test_dir(get_test_path("test_buffer_persist"));
  std::cout << "  ✓ test_buffer_persistence passed" << std::endl;
  return 0;
}

int test_buffer_lazy_loading() {
  std::cout << "  Running test_buffer_lazy_loading..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_lazy"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_lazy");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Lazy Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "lazy.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Write content to the file on disk
  std::string file_path = notebook_path + "/lazy.md";
  const char *initial_content = "Lazy loaded content";
  create_test_file(file_path, initial_content);

  // Open buffer - content should NOT be loaded yet
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "lazy.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Check buffer info - contentLoaded should be false
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buffer_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buffer_data["contentLoaded"].get<bool>(), false);
  vxcore_string_free(buffer_json);

  // Get content - should trigger lazy loading
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(content_ptr);
  ASSERT_EQ(content_size, strlen(initial_content));

  std::string loaded_content(static_cast<const char *>(content_ptr), content_size);
  ASSERT_EQ(loaded_content, std::string(initial_content));

  // Check buffer info again - contentLoaded should now be true
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  buffer_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buffer_data["contentLoaded"].get<bool>(), true);
  vxcore_string_free(buffer_json);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_lazy"));
  std::cout << "  ✓ test_buffer_lazy_loading passed" << std::endl;
  return 0;
}

// ============ Buffer Asset Tests (Filesystem Only) ============

int test_buffer_insert_asset_raw() {
  std::cout << "  Running test_buffer_insert_asset_raw..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_insert_asset_raw"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_insert_asset_raw").c_str(),
                               "{\"name\":\"Asset Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Insert asset with raw binary data (does NOT add to attachment list)
  const uint8_t image_data[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "screenshot.png", image_data,
                                       sizeof(image_data), &relative_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(relative_path);

  // Verify relative path format (should contain vx_assets and file uuid)
  std::string rel_path(relative_path);
  ASSERT_TRUE(rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(rel_path.find("screenshot.png") != std::string::npos);

  // Verify file was created on disk
  std::string notebook_root = get_test_path("test_buffer_insert_asset_raw");
  std::string asset_abs_path = notebook_root + "/" + rel_path;
  ASSERT_TRUE(path_exists(asset_abs_path));

  // Verify NOT added to attachment list (insert_asset_raw doesn't touch metadata)
  char *attachments_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  auto json = nlohmann::json::parse(attachments_json);
  ASSERT_EQ(json.size(), 0u);  // Should be empty
  vxcore_string_free(attachments_json);

  vxcore_string_free(relative_path);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_insert_asset_raw"));
  std::cout << "  ✓ test_buffer_insert_asset_raw passed" << std::endl;
  return 0;
}

int test_buffer_insert_asset_raw_raw_notebook() {
  std::cout << "  Running test_buffer_insert_asset_raw_raw_notebook..." << std::endl;
  cleanup_test_dir(get_test_path("test_buf_asset_raw_rawnb"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buf_asset_raw_rawnb").c_str(),
                               "{\"name\":\"Raw Asset Test\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const uint8_t image_data[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "screenshot.png", image_data,
                                       sizeof(image_data), &relative_path);
  ASSERT_EQ(err, VXCORE_OK);  // was VXCORE_ERR_UNSUPPORTED before the fix
  ASSERT_NOT_NULL(relative_path);

  std::string rel_path(relative_path);
  ASSERT_TRUE(rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(rel_path.find("screenshot.png") != std::string::npos);
  ASSERT_TRUE(path_exists(get_test_path("test_buf_asset_raw_rawnb") + "/" + rel_path));

  vxcore_string_free(relative_path);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buf_asset_raw_rawnb"));
  std::cout << "  ✓ test_buffer_insert_asset_raw_raw_notebook passed" << std::endl;
  return 0;
}

int test_buffer_attachments_raw_notebook_unsupported() {
  std::cout << "  Running test_buffer_attachments_raw_notebook_unsupported..." << std::endl;
  cleanup_test_dir(get_test_path("test_buf_attach_rawnb"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buf_attach_rawnb").c_str(),
                               "{\"name\":\"Raw Attach Test\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // insert_attachment: rejected, no output.
  std::string src = get_test_path("test_buf_attach_rawnb") + "/source.bin";
  write_file(src, "data");
  char *out_filename = nullptr;
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, src.c_str(), &out_filename);
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(out_filename);

  // get_attachments_folder: rejected.
  char *folder = nullptr;
  err = vxcore_buffer_get_attachments_folder(ctx, buffer_id, &folder);
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(folder);

  // list_attachments: rejected.
  char *list_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &list_json);
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(list_json);

  const auto original_tree = snapshot_attachment_test_tree(get_test_path("test_buf_attach_rawnb"));
  char sentinel = '\0';
  list_json = &sentinel;
  err = vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &list_json);
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(list_json);
  ASSERT_EQ(snapshot_attachment_test_tree(get_test_path("test_buf_attach_rawnb")), original_tree);

  // Sentinel file: the guard rejects BEFORE any path computation, so delete/rename
  // must not mutate ANY nearby filesystem state. (The real per-file target would be
  // <notebook>/vx_assets/<file-uuid>/..., but the guard short-circuits first, so any
  // sentinel location suffices to prove "no side effect after rejection".)
  std::string assets_dir = get_test_path("test_buf_attach_rawnb") + "/vx_assets";
  create_directory(assets_dir);
  std::string staged = assets_dir + "/existing.png";
  write_file(staged, "img");
  ASSERT_TRUE(path_exists(staged));

  const auto populated_tree = snapshot_attachment_test_tree(get_test_path("test_buf_attach_rawnb"));
  list_json = &sentinel;
  err = vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &list_json);
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(list_json);
  ASSERT_EQ(snapshot_attachment_test_tree(get_test_path("test_buf_attach_rawnb")), populated_tree);

  // delete_attachment: rejected, file untouched.
  err = vxcore_buffer_delete_attachment(ctx, buffer_id, "existing.png");
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_TRUE(path_exists(staged));

  // rename_attachment: rejected, original untouched, no renamed file created.
  char *new_name = nullptr;
  err = vxcore_buffer_rename_attachment(ctx, buffer_id, "existing.png", "renamed.png", &new_name);
  ASSERT_EQ(err, VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(new_name);
  ASSERT_TRUE(path_exists(staged));
  ASSERT_FALSE(path_exists(assets_dir + "/renamed.png"));

  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buf_attach_rawnb"));
  std::cout << "  ✓ test_buffer_attachments_raw_notebook_unsupported passed" << std::endl;
  return 0;
}

int test_buffer_asset_surface_raw_notebook() {
  std::cout << "  Running test_buffer_asset_surface_raw_notebook..." << std::endl;
  cleanup_test_dir(get_test_path("test_buf_asset_surface_rawnb"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err =
      vxcore_notebook_create(ctx, get_test_path("test_buf_asset_surface_rawnb").c_str(),
                             "{\"name\":\"Raw Asset Surface\"}", VXCORE_NOTEBOOK_RAW, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // get_assets_folder resolves + creates the folder for raw.
  char *assets_folder = nullptr;
  err = vxcore_buffer_get_assets_folder(ctx, buffer_id, &assets_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(assets_folder);
  ASSERT_TRUE(std::string(assets_folder).find("vx_assets") != std::string::npos);

  // insert_asset (copy an existing file) works for raw.
  std::string src = get_test_path("test_buf_asset_surface_rawnb") + "/pic.png";
  write_file(src, "imgbytes");
  char *rel = nullptr;
  err = vxcore_buffer_insert_asset(ctx, buffer_id, src.c_str(), &rel);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(rel);
  ASSERT_TRUE(std::string(rel).find("vx_assets") != std::string::npos);
  ASSERT_TRUE(path_exists(get_test_path("test_buf_asset_surface_rawnb") + "/" + std::string(rel)));

  vxcore_string_free(rel);
  vxcore_string_free(assets_folder);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buf_asset_surface_rawnb"));
  std::cout << "  ✓ test_buffer_asset_surface_raw_notebook passed" << std::endl;
  return 0;
}

int test_buffer_insert_asset() {
  std::cout << "  Running test_buffer_insert_asset..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_insert_asset"));
  create_directory(get_test_path("test_buffer_insert_asset"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_insert_asset").c_str(),
                               "{\"name\":\"Asset Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Exercise several streaming chunks, including NULs, CRLF and non-UTF8 bytes.
  std::string source_path = get_test_path("test_buffer_insert_asset") + "/source_image.png";
  std::string image_data(3 * 64 * 1024 + 17, '\0');
  for (size_t i = 0; i < image_data.size(); ++i) image_data[i] = static_cast<char>(i % 256);
  create_test_file(source_path, image_data);

  // Insert asset by copying file (does NOT add to attachment list)
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset(ctx, buffer_id, source_path.c_str(), &relative_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(relative_path);

  // Verify relative path format
  std::string rel_path(relative_path);
  ASSERT_TRUE(rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(rel_path.find("source_image.png") != std::string::npos);

  // Verify file was created on disk
  std::string notebook_root = get_test_path("test_buffer_insert_asset");
  std::string asset_abs_path = notebook_root + "/" + rel_path;
  ASSERT_TRUE(path_exists(asset_abs_path));
  ASSERT_EQ(read_file_content(asset_abs_path), image_data);
  ASSERT_EQ(read_file_content(source_path), image_data);
  const std::string second_bytes("different\0\xff\r\n", 13);
  create_test_file(source_path, second_bytes);
  char *second_path = nullptr;
  ASSERT_EQ(vxcore_buffer_insert_asset(ctx, buffer_id, source_path.c_str(), &second_path),
            VXCORE_OK);
  ASSERT_NOT_NULL(second_path);
  ASSERT_TRUE(std::string(second_path).find("source_image_1.png") != std::string::npos);
  ASSERT_EQ(read_file_content(notebook_root + "/" + second_path), second_bytes);
  ASSERT_EQ(read_file_content(asset_abs_path), image_data);
  ASSERT_EQ(read_file_content(source_path), second_bytes);
  vxcore_string_free(second_path);

  // A directory cannot be mistaken for an empty successfully copied file.
  const auto invalid_source = notebook_root + "/directory-source";
  create_directory(invalid_source);
  char *rejected_path = nullptr;
  ASSERT_EQ(vxcore_buffer_insert_asset(ctx, buffer_id, invalid_source.c_str(), &rejected_path),
            VXCORE_ERR_IO);
  ASSERT_NULL(rejected_path);
  for (const auto &entry :
       std::filesystem::directory_iterator(utf8_to_fs_path(asset_abs_path).parent_path())) {
    ASSERT_TRUE(fs_path_to_utf8(entry.path().filename()).find(".tmp-") == std::string::npos);
    ASSERT_NE(fs_path_to_utf8(entry.path().filename()), "directory-source");
  }
  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(ctx, notebook_id), VXCORE_OK);
  ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);

  vxcore_string_free(relative_path);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_insert_asset"));
  std::cout << "  ✓ test_buffer_insert_asset passed" << std::endl;
  return 0;
}

int test_buffer_delete_asset() {
  std::cout << "  Running test_buffer_delete_asset..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_delete_asset"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_delete_asset").c_str(),
                               "{\"name\":\"Asset Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Insert asset (raw - doesn't touch metadata)
  const uint8_t data[] = {0x89, 'P', 'N', 'G'};
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "to_delete.png", data, sizeof(data),
                                       &relative_path);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify file exists
  std::string notebook_root = get_test_path("test_buffer_delete_asset");
  std::string asset_abs_path = notebook_root + "/" + relative_path;
  ASSERT_TRUE(path_exists(asset_abs_path));

  // Delete asset (doesn't touch metadata)
  err = vxcore_buffer_delete_asset(ctx, buffer_id, relative_path);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify file is gone
  ASSERT_FALSE(path_exists(asset_abs_path));

  vxcore_string_free(relative_path);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_delete_asset"));
  std::cout << "  ✓ test_buffer_delete_asset passed" << std::endl;
  return 0;
}

int test_buffer_get_assets_folder() {
  std::cout << "  Running test_buffer_get_assets_folder..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_assets_folder"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_assets_folder").c_str(),
                               "{\"name\":\"Asset Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get assets folder (should create it lazily)
  char *assets_folder = nullptr;
  err = vxcore_buffer_get_assets_folder(ctx, buffer_id, &assets_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(assets_folder);

  // Verify folder exists
  ASSERT_TRUE(path_exists(assets_folder));
  ASSERT_TRUE(std::string(assets_folder).find("vx_assets") != std::string::npos);

  vxcore_string_free(assets_folder);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_assets_folder"));
  std::cout << "  ✓ test_buffer_get_assets_folder passed" << std::endl;
  return 0;
}

// ============ Buffer Attachment Tests (Filesystem + Metadata) ============

int test_buffer_insert_attachment() {
  std::cout << "  Running test_buffer_insert_attachment..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_insert_attachment"));
  create_directory(get_test_path("test_buffer_insert_attachment"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_insert_attachment").c_str(),
                               "{\"name\":\"Attachment Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create source file
  std::string source_path = get_test_path("test_buffer_insert_attachment") + "/document.pdf";
  write_file(source_path, "PDF content");

  // Insert attachment (copies file + adds to metadata)
  char *filename = nullptr;
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, source_path.c_str(), &filename);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(filename);
  ASSERT_EQ(std::string(filename), "document.pdf");

  const std::string config_path =
      get_test_path("test_buffer_insert_attachment") + "/vx_notebook/contents/vx.json";
  auto config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), nlohmann::json::array({"document.pdf"}));

  char *attachments_folder = nullptr;
  err = vxcore_buffer_get_attachments_folder(ctx, buffer_id, &attachments_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(attachments_folder);
  ASSERT_EQ(read_file_content(std::string(attachments_folder) + "/" + filename), "PDF content");
  vxcore_string_free(attachments_folder);

  // Verify attachment is in the list
  char *attachments_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  auto json = nlohmann::json::parse(attachments_json);
  ASSERT_EQ(json.size(), 1u);
  ASSERT_EQ(json[0].get<std::string>(), "document.pdf");
  vxcore_string_free(attachments_json);

  vxcore_string_free(filename);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_insert_attachment"));
  std::cout << "  ✓ test_buffer_insert_attachment passed" << std::endl;
  return 0;
}

int test_buffer_delete_attachment() {
  std::cout << "  Running test_buffer_delete_attachment..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_delete_attachment"));
  create_directory(get_test_path("test_buffer_delete_attachment"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_delete_attachment").c_str(),
                               "{\"name\":\"Attachment Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create and insert attachment
  std::string source_path = get_test_path("test_buffer_delete_attachment") + "/to_delete.zip";
  write_file(source_path, "ZIP content");

  char *filename = nullptr;
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, source_path.c_str(), &filename);
  ASSERT_EQ(err, VXCORE_OK);

  // Resolve attachment absolute path in assets folder
  char *attachments_folder = nullptr;
  err = vxcore_buffer_get_attachments_folder(ctx, buffer_id, &attachments_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(attachments_folder);
  std::string attachment_abs_path = std::string(attachments_folder) + "/" + filename;
  ASSERT_TRUE(path_exists(attachment_abs_path));
  vxcore_string_free(attachments_folder);

  // Verify in list
  char *attachments_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  auto json = nlohmann::json::parse(attachments_json);
  ASSERT_EQ(json.size(), 1u);
  vxcore_string_free(attachments_json);

  const std::string config_path =
      get_test_path("test_buffer_delete_attachment") + "/vx_notebook/contents/vx.json";
  auto config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), nlohmann::json::array({"to_delete.zip"}));

  // Delete attachment
  err = vxcore_buffer_delete_attachment(ctx, buffer_id, filename);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify removed from original assets folder
  ASSERT_FALSE(path_exists(attachment_abs_path));

  // Verify moved to recycle bin for bundled notebook
  std::string recycle_bin_path =
      get_test_path("test_buffer_delete_attachment") + "/vx_notebook/recycle_bin/" + filename;
  ASSERT_TRUE(path_exists(recycle_bin_path));

  // Verify removed from list
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  json = nlohmann::json::parse(attachments_json);
  ASSERT_EQ(json.size(), 0u);
  vxcore_string_free(attachments_json);

  vxcore_string_free(filename);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_delete_attachment"));
  std::cout << "  ✓ test_buffer_delete_attachment passed" << std::endl;
  return 0;
}

int test_buffer_rename_attachment() {
  std::cout << "  Running test_buffer_rename_attachment..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_rename_attachment"));
  create_directory(get_test_path("test_buffer_rename_attachment"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_rename_attachment").c_str(),
                               "{\"name\":\"Attachment Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create and insert attachment
  std::string source_path = get_test_path("test_buffer_rename_attachment") + "/old_name.pdf";
  write_file(source_path, "PDF content");

  char *filename = nullptr;
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, source_path.c_str(), &filename);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(std::string(filename), "old_name.pdf");

  char *attachments_folder = nullptr;
  err = vxcore_buffer_get_attachments_folder(ctx, buffer_id, &attachments_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(attachments_folder);
  const std::string assets_path = attachments_folder;
  vxcore_string_free(attachments_folder);

  // Rename attachment
  char *new_filename = nullptr;
  err = vxcore_buffer_rename_attachment(ctx, buffer_id, filename, "new_name.pdf", &new_filename);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(new_filename);
  ASSERT_EQ(std::string(new_filename), "new_name.pdf");

  ASSERT_FALSE(path_exists(assets_path + "/old_name.pdf"));
  ASSERT_EQ(read_file_content(assets_path + "/new_name.pdf"), "PDF content");
  const std::string config_path =
      get_test_path("test_buffer_rename_attachment") + "/vx_notebook/contents/vx.json";
  auto config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), nlohmann::json::array({"new_name.pdf"}));

  // Verify updated in list
  char *attachments_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  auto json = nlohmann::json::parse(attachments_json);
  ASSERT_EQ(json.size(), 1u);
  ASSERT_EQ(json[0].get<std::string>(), "new_name.pdf");
  vxcore_string_free(attachments_json);

  // A requested collision keeps its existing bytes/member, replacing only the
  // renamed member in one metadata publication with the actual suffixed name.
  const auto occupied_source = get_test_path("test_buffer_rename_attachment") + "/occupied.pdf";
  const std::string occupied_bytes("occupied\0\xff\r\n", 12);
  create_test_file(occupied_source, occupied_bytes);
  char *occupied_name = nullptr;
  ASSERT_EQ(
      vxcore_buffer_insert_attachment(ctx, buffer_id, occupied_source.c_str(), &occupied_name),
      VXCORE_OK);
  char *suffixed_name = nullptr;
  ASSERT_EQ(
      vxcore_buffer_rename_attachment(ctx, buffer_id, new_filename, occupied_name, &suffixed_name),
      VXCORE_OK);
  ASSERT_EQ(std::string(suffixed_name), "occupied_1.pdf");
  ASSERT_EQ(read_file_content(assets_path + "/occupied.pdf"), occupied_bytes);
  ASSERT_EQ(read_file_content(assets_path + "/occupied_1.pdf"), "PDF content");
  ASSERT_EQ(read_file_content(source_path), "PDF content");
  ASSERT_FALSE(path_exists(assets_path + "/new_name.pdf"));
  attachments_json = nullptr;
  ASSERT_EQ(vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json),
            nlohmann::json::array({"occupied_1.pdf", "occupied.pdf"}));
  vxcore_string_free(attachments_json);
  vxcore_string_free(occupied_name);
  vxcore_string_free(suffixed_name);
  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(ctx, notebook_id), VXCORE_OK);
  ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);

  vxcore_string_free(new_filename);
  vxcore_string_free(filename);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_rename_attachment"));
  std::cout << "  ✓ test_buffer_rename_attachment passed" << std::endl;
  return 0;
}

int test_buffer_legacy_attachment_metadata() {
  std::cout << "  Running test_buffer_legacy_attachment_metadata..." << std::endl;
  const std::string fixture_path = get_test_path("test_buffer_legacy_attachment_metadata");
  const std::string notebook_path = fixture_path + "/notebook";
  const char *note_path = "parent/nested/note.md";
  const std::string config_path = notebook_path + "/vx_notebook/contents/parent/nested/vx.json";
  cleanup_test_dir(fixture_path);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);
  char *notebook_id = nullptr;
  err = vxcore_notebook_create(
      ctx, notebook_path.c_str(),
      R"({"name":"Legacy Attachments","assetsFolder":"../../../shared-assets"})",
      VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);
  char *folder_id = nullptr;
  err = vxcore_folder_create_path(ctx, notebook_id, "parent/nested", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(folder_id);
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "parent/nested", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(file_id);
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, note_path, &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const std::string source_path = notebook_path + "/document.pdf";
  write_file(source_path, "attachment content");
  char *filename = nullptr;
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, source_path.c_str(), &filename);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(filename);
  ASSERT_EQ(std::string(filename), "document.pdf");
  vxcore_string_free(filename);

  // An untracked generic asset also supplies the later rename collision.
  const std::string generic_source = notebook_path + "/occupied.pdf";
  write_file(generic_source, "unrelated generic asset");
  char *generic_relative_path = nullptr;
  err = vxcore_buffer_insert_asset(ctx, buffer_id, generic_source.c_str(), &generic_relative_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(generic_relative_path);
  const std::string generic_path = notebook_path + "/" + generic_relative_path;
  vxcore_string_free(generic_relative_path);
  ASSERT_EQ(read_file_content(generic_path), "unrelated generic asset");

  char *attachments_folder = nullptr;
  err = vxcore_buffer_get_attachments_folder(ctx, buffer_id, &attachments_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(attachments_folder);
  const std::string assets_path = attachments_folder;
  vxcore_string_free(attachments_folder);
  ASSERT_EQ(read_file_content(assets_path + "/document.pdf"), "attachment content");
  ASSERT_EQ(read_file_content(assets_path + "/occupied.pdf"), "unrelated generic asset");

  // Tear down all cached folder state before replacing the existing disk fixture.
  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(buffer_id);
  buffer_id = nullptr;
  vxcore_string_free(notebook_id);
  notebook_id = nullptr;
  vxcore_context_destroy(ctx);
  ctx = nullptr;

  ASSERT_TRUE(path_exists(config_path));
  auto config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("name"), "note.md");
  const std::string windows_prefix =
      "parent\\nested\\old-assets\\00000000-0000-4000-8000-000000000001\\";
  const std::string posix_prefix =
      "other/parent/custom-assets/00000000-0000-4000-8000-000000000002/";
  config.at("files").at(0)["attachments"] = nlohmann::json::array(
      {"../shared-assets/" + config.at("files").at(0).at("id").get<std::string>() + "/document.pdf",
       windows_prefix + "document.pdf", "document.pdf", posix_prefix + "document.pdf"});
  config["modifiedUtc"] = config.at("modifiedUtc").get<int64_t>() + 1000;
  const std::string legacy_bytes = config.dump(2);
  write_file(config_path, legacy_bytes);

  err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_notebook_open(ctx, notebook_path.c_str(), &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_open(ctx, notebook_id, note_path, &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  char *attachments_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array({"document.pdf"}));
  vxcore_string_free(attachments_json);
  err = vxcore_node_list_attachments(ctx, notebook_id, note_path, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array({"document.pdf"}));
  vxcore_string_free(attachments_json);
  ASSERT_EQ(read_file_content(config_path), legacy_bytes);

  // Adding the canonical name of a legacy entry is a true no-op, not a migration save.
  err = vxcore_file_add_attachment(ctx, notebook_id, note_path, "document.pdf");
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(read_file_content(config_path), legacy_bytes);
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array({"document.pdf"}));
  vxcore_string_free(attachments_json);

  // Reject invalid basenames before touching the physical attachment or its metadata.
  char *new_filename = nullptr;
  err = vxcore_buffer_rename_attachment(ctx, buffer_id, "document.pdf", "C:escape.pdf",
                                        &new_filename);
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);
  err = vxcore_buffer_delete_attachment(ctx, buffer_id, "../document.pdf");
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(read_file_content(assets_path + "/document.pdf"), "attachment content");
  ASSERT_EQ(read_file_content(config_path), legacy_bytes);

  err = vxcore_buffer_rename_attachment(ctx, buffer_id, "document.pdf", "occupied.pdf",
                                        &new_filename);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(new_filename);
  const std::string renamed_name = new_filename;
  vxcore_string_free(new_filename);
  ASSERT_NE(renamed_name, "occupied.pdf");
  ASSERT_NE(renamed_name, "document.pdf");
  ASSERT_EQ(renamed_name.find_first_of("/\\"), std::string::npos);
  ASSERT_FALSE(path_exists(assets_path + "/document.pdf"));
  ASSERT_EQ(read_file_content(assets_path + "/" + renamed_name), "attachment content");
  ASSERT_EQ(read_file_content(generic_path), "unrelated generic asset");
  config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), nlohmann::json::array({renamed_name}));
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array({renamed_name}));
  vxcore_string_free(attachments_json);

  err = vxcore_buffer_delete_attachment(ctx, buffer_id, renamed_name.c_str());
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_FALSE(path_exists(assets_path + "/" + renamed_name));
  ASSERT_EQ(read_file_content(notebook_path + "/vx_notebook/recycle_bin/" + renamed_name),
            "attachment content");
  ASSERT_EQ(read_file_content(generic_path), "unrelated generic asset");
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array());
  vxcore_string_free(attachments_json);

  // Metadata-only replacement normalizes both separator styles and preserves first-seen order.
  const auto replacement = nlohmann::json::array(
      {windows_prefix + "report.zip", "document.pdf", posix_prefix + "document.pdf", "report.zip"});
  err = vxcore_file_update_attachments(ctx, notebook_id, note_path, replacement.dump().c_str());
  ASSERT_EQ(err, VXCORE_OK);
  auto expected = nlohmann::json::array({"report.zip", "document.pdf"});
  config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), expected);
  err = vxcore_node_list_attachments(ctx, notebook_id, note_path, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), expected);
  vxcore_string_free(attachments_json);

  err =
      vxcore_file_add_attachment(ctx, notebook_id, note_path, (posix_prefix + "third.txt").c_str());
  ASSERT_EQ(err, VXCORE_OK);
  expected.push_back("third.txt");
  config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), expected);
  const std::string added_bytes = read_file_content(config_path);
  err = vxcore_file_add_attachment(ctx, notebook_id, note_path,
                                   (windows_prefix + "third.txt").c_str());
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(read_file_content(config_path), added_bytes);

  err = vxcore_file_delete_attachment(ctx, notebook_id, note_path,
                                      (windows_prefix + "document.pdf").c_str());
  ASSERT_EQ(err, VXCORE_OK);
  expected = nlohmann::json::array({"report.zip", "third.txt"});
  config = nlohmann::json::parse(read_file_content(config_path));
  ASSERT_EQ(config.at("files").at(0).at("attachments"), expected);

  // Reject traversal before changing either the live list or the persisted record.
  const std::string valid_bytes = read_file_content(config_path);
  err = vxcore_file_add_attachment(ctx, notebook_id, note_path, "..\\outside.pdf");
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(read_file_content(config_path), valid_bytes);
  err = vxcore_file_delete_attachment(ctx, notebook_id, note_path,
                                      (posix_prefix + "../report.zip").c_str());
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(read_file_content(config_path), valid_bytes);
  const auto invalid_replacement =
      nlohmann::json::array({"replacement.zip", windows_prefix + "..\\third.txt"});
  err = vxcore_file_update_attachments(ctx, notebook_id, note_path,
                                       invalid_replacement.dump().c_str());
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(read_file_content(config_path), valid_bytes);
  err = vxcore_node_list_attachments(ctx, notebook_id, note_path, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), expected);
  vxcore_string_free(attachments_json);
  ASSERT_EQ(read_file_content(generic_path), "unrelated generic asset");

  err = vxcore_file_update_attachments(ctx, notebook_id, note_path, "[]");
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(read_file_content(generic_path), "unrelated generic asset");

  err = vxcore_notebook_close(ctx, notebook_id);
  ASSERT_EQ(err, VXCORE_OK);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(fixture_path);
  std::cout << "  test_buffer_legacy_attachment_metadata passed" << std::endl;
  return 0;
}

int test_buffer_list_attachments() {
  std::cout << "  Running test_buffer_list_attachments..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_list_attachments"));
  create_directory(get_test_path("test_buffer_list_attachments"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_list_attachments").c_str(),
                               "{\"name\":\"Attachment Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create and insert multiple attachments
  std::string source1 = get_test_path("test_buffer_list_attachments") + "/doc1.pdf";
  std::string source2 = get_test_path("test_buffer_list_attachments") + "/doc2.zip";
  write_file(source1, "PDF content");
  write_file(source2, "ZIP content");

  char *filename1 = nullptr;
  char *filename2 = nullptr;
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, source1.c_str(), &filename1);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_insert_attachment(ctx, buffer_id, source2.c_str(), &filename2);
  ASSERT_EQ(err, VXCORE_OK);

  // List attachments
  char *attachments_json = nullptr;
  err = vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);

  auto json = nlohmann::json::parse(attachments_json);
  ASSERT_TRUE(json.is_array());
  ASSERT_EQ(json.size(), 2u);

  vxcore_string_free(attachments_json);
  vxcore_string_free(filename1);
  vxcore_string_free(filename2);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_list_attachments"));
  std::cout << "  ✓ test_buffer_list_attachments passed" << std::endl;
  return 0;
}

int test_buffer_list_unindexed_attachments() {
  std::cout << "  Running test_buffer_list_unindexed_attachments..." << std::endl;
  const std::string notebook_path = get_test_path("test_buffer_list_unindexed_attachments");
  const std::string config_path = notebook_path + "/vx_notebook/contents/vx.json";
  const std::string note_path = notebook_path + "/note.md";
  const std::string note_content = "# Attachment scan\n![unused](unused.png)\n";
  cleanup_test_dir(notebook_path);

  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Attachment Scan\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id), VXCORE_OK);
  write_file(note_path, note_content);
  ASSERT_EQ(read_file_content(note_path), note_content);
  char *buffer_id = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id), VXCORE_OK);

  char *folder = nullptr;
  ASSERT_EQ(vxcore_node_get_attachments_folder(ctx, notebook_id, "note.md", &folder), VXCORE_OK);
  ASSERT_NOT_NULL(folder);
  const std::string assets_path = folder;
  vxcore_string_free(folder);
  ASSERT_FALSE(path_exists(assets_path));
  const auto empty_tree = snapshot_attachment_test_tree(notebook_path);
  char *attachments_json = nullptr;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array());
  vxcore_string_free(attachments_json);
  ASSERT_FALSE(path_exists(assets_path));
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), empty_tree);

  create_directory(assets_path + "/nested");
  const std::string unicode_name = "资料 résumé 01.pdf";
  const auto contents = nlohmann::json::object({{"indexed.pdf", "indexed PDF bytes"},
                                                {"loose.pdf", "loose PDF bytes"},
                                                {"unused.png", std::string("PNG\0bytes", 9)},
                                                {unicode_name, "Unicode filename bytes"},
                                                {"nested/child.txt", "nested bytes"}});
  for (auto it = contents.begin(); it != contents.end(); ++it) {
    write_file(assets_path + "/" + it.key(), it.value().get<std::string>());
    ASSERT_EQ(read_file_content(assets_path + "/" + it.key()), it.value().get<std::string>());
  }
  ASSERT_EQ(vxcore_file_add_attachment(ctx, notebook_id, "note.md", "indexed.pdf"), VXCORE_OK);

  // A file symlink must not become an attachment, even if its target is eligible.
  std::error_code link_error;
  std::filesystem::create_symlink(utf8_to_fs_path(assets_path + "/loose.pdf"),
                                  utf8_to_fs_path(assets_path + "/linked.pdf"), link_error);
  if (link_error) {
    bool unavailable = link_error == std::errc::permission_denied ||
                       link_error == std::errc::operation_not_permitted ||
                       link_error == std::errc::operation_not_supported;
#ifdef _WIN32
    unavailable = unavailable || link_error.value() == ERROR_PRIVILEGE_NOT_HELD;
#endif
    ASSERT_TRUE(unavailable);
    std::cout << "    SKIP file symlink exclusion: platform/privilege unavailable: "
              << link_error.message() << std::endl;
  } else {
    ASSERT_TRUE(std::filesystem::is_symlink(utf8_to_fs_path(assets_path + "/linked.pdf")));
  }

  const auto original_tree = snapshot_attachment_test_tree(notebook_path);
  const auto original_assets = snapshot_attachment_test_tree(assets_path);
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);
  ASSERT_EQ(nlohmann::json::parse(attachments_json),
            nlohmann::json::array({"loose.pdf", "unused.png", unicode_name}));
  vxcore_string_free(attachments_json);
  ASSERT_EQ(vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);
  ASSERT_EQ(nlohmann::json::parse(attachments_json), nlohmann::json::array({"indexed.pdf"}));
  vxcore_string_free(attachments_json);
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), original_tree);

  // Register in place twice: exactly one metadata entry, no copy or suffixed filename.
  ASSERT_EQ(vxcore_file_add_attachment(ctx, notebook_id, "note.md", "loose.pdf"), VXCORE_OK);
  const auto registered_tree = snapshot_attachment_test_tree(notebook_path);
  ASSERT_EQ(vxcore_file_add_attachment(ctx, notebook_id, "note.md", "loose.pdf"), VXCORE_OK);
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), registered_tree);
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);
  ASSERT_EQ(nlohmann::json::parse(attachments_json),
            nlohmann::json::array({"unused.png", unicode_name}));
  vxcore_string_free(attachments_json);
  ASSERT_EQ(vxcore_buffer_list_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);
  const auto expected_index = nlohmann::json::array({"indexed.pdf", "loose.pdf"});
  ASSERT_EQ(nlohmann::json::parse(attachments_json), expected_index);
  vxcore_string_free(attachments_json);
  ASSERT_EQ(
      nlohmann::json::parse(read_file_content(config_path)).at("files").at(0).at("attachments"),
      expected_index);
  ASSERT_EQ(snapshot_attachment_test_tree(assets_path), original_assets);
  ASSERT_EQ(read_file_content(note_path), note_content);
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), registered_tree);

  // The core reports filesystem facts: hidden files and VNote-owned sidecars are not filtered.
  write_file(assets_path + "/.hidden.txt", "ordinary hidden file");
  write_file(assets_path + "/comments.json", "{}");
  write_file(assets_path + "/.gitkeep", "");
  const auto sidecar_tree = snapshot_attachment_test_tree(notebook_path);
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json), VXCORE_OK);
  ASSERT_NOT_NULL(attachments_json);
  ASSERT_EQ(nlohmann::json::parse(attachments_json),
            nlohmann::json::array(
                {".gitkeep", ".hidden.txt", "comments.json", "unused.png", unicode_name}));
  vxcore_string_free(attachments_json);
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), sidecar_tree);

  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(notebook_path);
  std::cout << "  test_buffer_list_unindexed_attachments passed" << std::endl;
  return 0;
}

int test_buffer_list_unindexed_attachments_errors() {
  std::cout << "  Running test_buffer_list_unindexed_attachments_errors..." << std::endl;
  const std::string notebook_path = get_test_path("test_buffer_list_unindexed_attachments_errors");
  cleanup_test_dir(notebook_path);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *notebook_id = nullptr;
  ASSERT_EQ(vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Scan Errors\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &notebook_id),
            VXCORE_OK);
  char *file_id = nullptr;
  ASSERT_EQ(vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id), VXCORE_OK);
  char *buffer_id = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id), VXCORE_OK);
  const auto original_tree = snapshot_attachment_test_tree(notebook_path);

  // Start with non-null outputs so failures must actively clear them.
  char sentinel = '\0';
  char *attachments_json = &sentinel;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(nullptr, buffer_id, &attachments_json),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(attachments_json);
  attachments_json = &sentinel;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, nullptr, &attachments_json),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(attachments_json);
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, nullptr),
            VXCORE_ERR_NULL_POINTER);
  attachments_json = &sentinel;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, "missing-buffer", &attachments_json),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(attachments_json);
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), original_tree);

  char *folder = nullptr;
  ASSERT_EQ(vxcore_node_get_attachments_folder(ctx, notebook_id, "note.md", &folder), VXCORE_OK);
  ASSERT_NOT_NULL(folder);
  const std::string assets_path = folder;
  vxcore_string_free(folder);
  ASSERT_FALSE(path_exists(assets_path));
  std::filesystem::create_directories(utf8_to_fs_path(assets_path).parent_path());
  write_file(assets_path, "not a directory");
  ASSERT_EQ(read_file_content(assets_path), "not a directory");
  const auto blocked_tree = snapshot_attachment_test_tree(notebook_path);
  attachments_json = &sentinel;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json),
            VXCORE_ERR_IO);
  ASSERT_NULL(attachments_json);
  ASSERT_EQ(snapshot_attachment_test_tree(notebook_path), blocked_tree);

  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(notebook_path);
  std::cout << "  test_buffer_list_unindexed_attachments_errors passed" << std::endl;
  return 0;
}

int test_buffer_list_unindexed_attachments_external_unsupported() {
  std::cout << "  Running test_buffer_list_unindexed_attachments_external_unsupported..."
            << std::endl;
  const std::string fixture_path = get_test_path("test_buffer_unindexed_external");
  const std::string note_path = fixture_path + "/external.md";
  cleanup_test_dir(fixture_path);
  create_directory(fixture_path);
  write_file(note_path, "External note bytes");
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *buffer_id = nullptr;
  ASSERT_EQ(vxcore_buffer_open(ctx, nullptr, note_path.c_str(), &buffer_id), VXCORE_OK);

  const auto original_tree = snapshot_attachment_test_tree(fixture_path);
  char sentinel = '\0';
  char *attachments_json = &sentinel;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(attachments_json);
  ASSERT_EQ(snapshot_attachment_test_tree(fixture_path), original_tree);

  // Even when an external attachment directory exists, there is no authoritative index.
  char *folder = nullptr;
  ASSERT_EQ(vxcore_buffer_get_attachments_folder(ctx, buffer_id, &folder), VXCORE_OK);
  ASSERT_NOT_NULL(folder);
  write_file(std::string(folder) + "/loose.txt", "external attachment bytes");
  ASSERT_EQ(read_file_content(std::string(folder) + "/loose.txt"), "external attachment bytes");
  vxcore_string_free(folder);
  const auto populated_tree = snapshot_attachment_test_tree(fixture_path);
  attachments_json = &sentinel;
  ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer_id, &attachments_json),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(attachments_json);
  ASSERT_EQ(snapshot_attachment_test_tree(fixture_path), populated_tree);

  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  vxcore_string_free(buffer_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(fixture_path);
  std::cout << "  test_buffer_list_unindexed_attachments_external_unsupported passed" << std::endl;
  return 0;
}

int test_buffer_get_attachments_folder() {
  std::cout << "  Running test_buffer_get_attachments_folder..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_attachments_folder"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_attachments_folder").c_str(),
                               "{\"name\":\"Attachment Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get attachments folder (should create it lazily)
  char *attachments_folder = nullptr;
  err = vxcore_buffer_get_attachments_folder(ctx, buffer_id, &attachments_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(attachments_folder);

  // Verify folder exists and is same as assets folder
  ASSERT_TRUE(path_exists(attachments_folder));
  ASSERT_TRUE(std::string(attachments_folder).find("vx_assets") != std::string::npos);

  vxcore_string_free(attachments_folder);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_attachments_folder"));
  std::cout << "  ✓ test_buffer_get_attachments_folder passed" << std::endl;
  return 0;
}

int test_buffer_external_asset() {
  std::cout << "  Running test_buffer_external_asset..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_external_asset"));
  create_directory(get_test_path("test_buffer_external_asset"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Create an external file
  std::string ext_file_path = get_test_path("test_buffer_external_asset") + "/notes.md";
  write_file(ext_file_path, "# External Notes\n");

  // Open buffer for external file (notebook_id = NULL)
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, ext_file_path.c_str(), &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Insert asset (raw binary data)
  const uint8_t data[] = {0x89, 'P', 'N', 'G'};
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "image.png", data, sizeof(data),
                                       &relative_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(relative_path);

  // Verify relative path format (should be notes_assets/image.png)
  std::string rel_path(relative_path);
  ASSERT_TRUE(rel_path.find("notes_assets") != std::string::npos);
  ASSERT_TRUE(rel_path.find("image.png") != std::string::npos);

  // Verify file was created
  std::string asset_abs_path = get_test_path("test_buffer_external_asset") + "/" + rel_path;
  ASSERT_TRUE(path_exists(asset_abs_path));

  vxcore_string_free(relative_path);
  vxcore_string_free(buffer_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_external_asset"));
  std::cout << "  ✓ test_buffer_external_asset passed" << std::endl;
  return 0;
}

int test_buffer_asset_unique_name() {
  std::cout << "  Running test_buffer_asset_unique_name..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_asset_unique"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_asset_unique").c_str(),
                               "{\"name\":\"Asset Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Insert same-named assets multiple times (using raw)
  const uint8_t data[] = {0x89, 'P', 'N', 'G'};
  const uint8_t second_data[] = {0, 0xff, '\r', '\n', 1};
  const uint8_t third_data[] = {0x80, 0, 'x'};
  char *path1 = nullptr;
  char *path2 = nullptr;
  char *path3 = nullptr;

  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "image.png", data, sizeof(data), &path1);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "image.png", second_data,
                                       sizeof(second_data), &path2);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "image.png", third_data, sizeof(third_data),
                                       &path3);
  ASSERT_EQ(err, VXCORE_OK);

  // All paths should be different
  ASSERT_NE(std::string(path1), std::string(path2));
  ASSERT_NE(std::string(path2), std::string(path3));
  ASSERT_NE(std::string(path1), std::string(path3));

  // Should have image.png, image_1.png, image_2.png
  ASSERT_TRUE(std::string(path1).find("image.png") != std::string::npos);
  ASSERT_TRUE(std::string(path2).find("image_1.png") != std::string::npos);
  ASSERT_TRUE(std::string(path3).find("image_2.png") != std::string::npos);
  const auto root = get_test_path("test_buffer_asset_unique");
  ASSERT_EQ(read_file_content(root + "/" + path1),
            std::string(reinterpret_cast<const char *>(data), sizeof(data)));
  ASSERT_EQ(read_file_content(root + "/" + path2),
            std::string(reinterpret_cast<const char *>(second_data), sizeof(second_data)));
  ASSERT_EQ(read_file_content(root + "/" + path3),
            std::string(reinterpret_cast<const char *>(third_data), sizeof(third_data)));
  ASSERT_EQ(vxcore_buffer_close(ctx, buffer_id), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(ctx, notebook_id), VXCORE_OK);
  ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);

  vxcore_string_free(path1);
  vxcore_string_free(path2);
  vxcore_string_free(path3);
  vxcore_string_free(file_id);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_asset_unique"));
  std::cout << "  ✓ test_buffer_asset_unique_name passed" << std::endl;
  return 0;
}

int test_buffer_backup_cleanup_on_save() {
  std::cout << "  Running test_buffer_backup_cleanup_on_save..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_backup_cleanup_on_save"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_backup_cleanup_on_save");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Backup Cleanup Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *content = "cleanup save test";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, content, strlen(content));
  ASSERT_EQ(err, VXCORE_OK);

  // Write backup and verify it exists
  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  std::string backup_path = notebook_path + "/test.md.vswp";
  ASSERT_TRUE(std::filesystem::exists(backup_path));

  // Save buffer — should auto-delete backup
  err = vxcore_buffer_save(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify backup was auto-deleted
  ASSERT_FALSE(std::filesystem::exists(backup_path));

  // Verify original file has the saved content
  std::string file_path = notebook_path + "/test.md";
  std::string disk_content = read_file_content(file_path);
  ASSERT_EQ(disk_content, std::string(content));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_backup_cleanup_on_save"));
  std::cout << "  ✓ test_buffer_backup_cleanup_on_save passed" << std::endl;
  return 0;
}

int test_buffer_backup_cleanup_on_close() {
  std::cout << "  Running test_buffer_backup_cleanup_on_close..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_backup_cleanup_on_close"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_backup_cleanup_on_close");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Backup Cleanup Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  const char *content = "cleanup close test";
  err = vxcore_buffer_set_content_raw(ctx, buffer_id, content, strlen(content));
  ASSERT_EQ(err, VXCORE_OK);

  // Write backup and verify it exists
  err = vxcore_buffer_write_backup(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  std::string backup_path = notebook_path + "/test.md.vswp";
  ASSERT_TRUE(std::filesystem::exists(backup_path));

  // Close buffer — should auto-delete backup
  err = vxcore_buffer_close(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify backup was auto-deleted
  ASSERT_FALSE(std::filesystem::exists(backup_path));

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_backup_cleanup_on_close"));
  std::cout << "  ✓ test_buffer_backup_cleanup_on_close passed" << std::endl;
  return 0;
}

int test_buffer_rename_file_updates_path() {
  std::cout << "  Running test_buffer_rename_file_updates_path..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_rename_file_updates_path"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_rename_file_updates_path").c_str(),
                               "{\"name\":\"Rename Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a file and open its buffer
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Verify initial filePath is "test.md"
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("test.md"));
  vxcore_string_free(buffer_json);

  // Save the buffer ID for later comparison
  std::string original_buffer_id(buffer_id);

  // Rename the file
  err = vxcore_node_rename(ctx, notebook_id, "test.md", "renamed.md");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify buffer's filePath is now "renamed.md"
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("renamed.md"));
  vxcore_string_free(buffer_json);

  // Verify buffer ID is unchanged
  ASSERT_EQ(buf_data["id"].get<std::string>(), original_buffer_id);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_rename_file_updates_path"));
  std::cout << "  ✓ test_buffer_rename_file_updates_path passed" << std::endl;
  return 0;
}

int test_buffer_rename_folder_updates_paths() {
  std::cout << "  Running test_buffer_rename_folder_updates_paths..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_rename_folder_updates_paths"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(
      ctx, get_test_path("test_buffer_rename_folder_updates_paths").c_str(),
      "{\"name\":\"Rename Folder Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create folder "docs" and two files inside it
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "docs", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs", "note.md", &file_id1);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs", "readme.md", &file_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffers for both files
  char *buffer_id1 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "docs/note.md", &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "docs/readme.md", &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Save buffer IDs for later comparison
  std::string original_buffer_id1(buffer_id1);
  std::string original_buffer_id2(buffer_id2);

  // Rename folder "docs" to "documentation"
  err = vxcore_node_rename(ctx, notebook_id, "docs", "documentation");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify first buffer's filePath is "documentation/note.md"
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id1, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data1 = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data1["filePath"].get<std::string>(), std::string("documentation/note.md"));
  vxcore_string_free(buffer_json);

  // Verify second buffer's filePath is "documentation/readme.md"
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id2, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data2 = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data2["filePath"].get<std::string>(), std::string("documentation/readme.md"));
  vxcore_string_free(buffer_json);

  // Verify buffer IDs are unchanged
  ASSERT_EQ(buf_data1["id"].get<std::string>(), original_buffer_id1);
  ASSERT_EQ(buf_data2["id"].get<std::string>(), original_buffer_id2);

  // Verify provider is functional after rename: insert asset into buffer1
  // This proves the StandardBufferProvider's cached file_path_ was updated
  const uint8_t asset_data[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id1, "post_rename.png", asset_data,
                                       sizeof(asset_data), &relative_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(relative_path);

  // Verify asset was created under the renamed folder path
  std::string rel_path(relative_path);
  ASSERT_TRUE(rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(rel_path.find("post_rename.png") != std::string::npos);

  // Verify the file actually exists on disk
  std::string notebook_root = get_test_path("test_buffer_rename_folder_updates_paths");
  std::string asset_abs_path = notebook_root + "/" + rel_path;
  ASSERT_TRUE(path_exists(asset_abs_path));

  vxcore_string_free(relative_path);
  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id1);
  vxcore_string_free(file_id2);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_rename_folder_updates_paths"));
  std::cout << "  ✓ test_buffer_rename_folder_updates_paths passed" << std::endl;
  return 0;
}

int test_buffer_rename_no_affect_other_buffers() {
  std::cout << "  Running test_buffer_rename_no_affect_other_buffers..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_rename_no_affect_other"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_rename_no_affect_other").c_str(),
                               "{\"name\":\"Rename Isolation Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create two files
  char *file_id_a = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "a.md", &file_id_a);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id_b = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "b.md", &file_id_b);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffers for both
  char *buffer_id_a = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "a.md", &buffer_id_a);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id_b = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "b.md", &buffer_id_b);
  ASSERT_EQ(err, VXCORE_OK);

  // Rename "a.md" to "c.md"
  err = vxcore_node_rename(ctx, notebook_id, "a.md", "c.md");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify buffer A now has filePath "c.md"
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id_a, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data_a = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data_a["filePath"].get<std::string>(), std::string("c.md"));
  vxcore_string_free(buffer_json);

  // Verify buffer B still has filePath "b.md" (unaffected)
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id_b, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data_b = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data_b["filePath"].get<std::string>(), std::string("b.md"));
  vxcore_string_free(buffer_json);

  vxcore_string_free(buffer_id_a);
  vxcore_string_free(buffer_id_b);
  vxcore_string_free(file_id_a);
  vxcore_string_free(file_id_b);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_rename_no_affect_other"));
  std::cout << "  ✓ test_buffer_rename_no_affect_other_buffers passed" << std::endl;
  return 0;
}

int test_buffer_rename_provider_functional() {
  std::cout << "  Running test_buffer_rename_provider_functional..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_rename_provider"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_rename_provider").c_str(),
                               "{\"name\":\"Provider Rename Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create folder "notes" and a file inside it
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "notes", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "notes", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer for "notes/test.md"
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "notes/test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Verify initial filePath
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("notes/test.md"));
  vxcore_string_free(buffer_json);

  // Step 3: Insert asset BEFORE rename — verify it works and path relates to "notes/test.md"
  const uint8_t image_data1[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  char *pre_rename_asset_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "before_rename.png", image_data1,
                                       sizeof(image_data1), &pre_rename_asset_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(pre_rename_asset_path);

  // Verify pre-rename asset path format
  std::string pre_rel_path(pre_rename_asset_path);
  ASSERT_TRUE(pre_rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(pre_rel_path.find("before_rename.png") != std::string::npos);

  // Verify pre-rename asset exists on disk
  std::string notebook_root = get_test_path("test_buffer_rename_provider");
  std::string pre_asset_abs = notebook_root + "/" + pre_rel_path;
  ASSERT_TRUE(path_exists(pre_asset_abs));

  // Get assets folder BEFORE rename for comparison
  char *pre_assets_folder = nullptr;
  err = vxcore_buffer_get_assets_folder(ctx, buffer_id, &pre_assets_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(pre_assets_folder);
  std::string pre_assets_folder_str(pre_assets_folder);
  vxcore_string_free(pre_assets_folder);

  // Step 4: Rename the file from "notes/test.md" to "renamed.md"
  err = vxcore_node_rename(ctx, notebook_id, "notes/test.md", "renamed.md");
  ASSERT_EQ(err, VXCORE_OK);

  // Step 5: Verify buffer filePath updated
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("notes/renamed.md"));
  vxcore_string_free(buffer_json);

  // Step 6: Insert asset AFTER rename — proves provider uses updated path
  const uint8_t image_data2[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46};
  char *post_rename_asset_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "after_rename.jpg", image_data2,
                                       sizeof(image_data2), &post_rename_asset_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(post_rename_asset_path);

  // Verify post-rename asset path format
  std::string post_rel_path(post_rename_asset_path);
  ASSERT_TRUE(post_rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(post_rel_path.find("after_rename.jpg") != std::string::npos);

  // Verify post-rename asset exists on disk
  std::string post_asset_abs = notebook_root + "/" + post_rel_path;
  ASSERT_TRUE(path_exists(post_asset_abs));

  // Step 7: Get assets folder AFTER rename — verify it resolves to new location
  char *post_assets_folder = nullptr;
  err = vxcore_buffer_get_assets_folder(ctx, buffer_id, &post_assets_folder);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(post_assets_folder);
  std::string post_assets_folder_str(post_assets_folder);

  // The assets folder should reference the renamed file's location
  ASSERT_TRUE(path_exists(post_assets_folder_str));
  ASSERT_TRUE(post_assets_folder_str.find("vx_assets") != std::string::npos);

  // Assets folder uses UUID-based path, so it should NOT change on file rename
  ASSERT_EQ(pre_assets_folder_str, post_assets_folder_str);

  vxcore_string_free(post_assets_folder);

  // Step 8: Cleanup
  vxcore_string_free(pre_rename_asset_path);
  vxcore_string_free(post_rename_asset_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_rename_provider"));
  std::cout << "  ✓ test_buffer_rename_provider_functional passed" << std::endl;
  return 0;
}

// ============ Buffer Path Update on Move Tests ============

int test_buffer_move_file_updates_path() {
  std::cout << "  Running test_buffer_move_file_updates_path..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_move_file_updates_path"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_move_file_updates_path").c_str(),
                               "{\"name\":\"Move File Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create subfolder "sub" and file "sub/test.md"
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "sub", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "sub", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer for "sub/test.md"
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "sub/test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Verify initial filePath is "sub/test.md"
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("sub/test.md"));
  vxcore_string_free(buffer_json);

  // Save the buffer ID for later comparison
  std::string original_buffer_id(buffer_id);

  // Move file from "sub/test.md" to root
  err = vxcore_node_move(ctx, notebook_id, "sub/test.md", ".");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify buffer's filePath is now "test.md"
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("test.md"));
  vxcore_string_free(buffer_json);

  // Verify buffer ID is unchanged
  ASSERT_EQ(buf_data["id"].get<std::string>(), original_buffer_id);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_move_file_updates_path"));
  std::cout << "  ✓ test_buffer_move_file_updates_path passed" << std::endl;
  return 0;
}

int test_buffer_move_folder_updates_paths() {
  std::cout << "  Running test_buffer_move_folder_updates_paths..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_move_folder_updates_paths"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_move_folder_updates_paths").c_str(),
                               "{\"name\":\"Move Folder Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create folder "src" with two files
  char *src_folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "src", &src_folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "src", "a.md", &file_id1);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "src", "b.md", &file_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Create destination folder "dest"
  char *dest_folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "dest", &dest_folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffers for both files
  char *buffer_id1 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "src/a.md", &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "src/b.md", &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Save buffer IDs for later comparison
  std::string original_buffer_id1(buffer_id1);
  std::string original_buffer_id2(buffer_id2);

  // Move folder "src" under "dest"
  err = vxcore_node_move(ctx, notebook_id, "src", "dest");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify first buffer's filePath is "dest/src/a.md"
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id1, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data1 = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data1["filePath"].get<std::string>(), std::string("dest/src/a.md"));
  vxcore_string_free(buffer_json);

  // Verify second buffer's filePath is "dest/src/b.md"
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id2, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data2 = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data2["filePath"].get<std::string>(), std::string("dest/src/b.md"));
  vxcore_string_free(buffer_json);

  // Verify buffer IDs are unchanged
  ASSERT_EQ(buf_data1["id"].get<std::string>(), original_buffer_id1);
  ASSERT_EQ(buf_data2["id"].get<std::string>(), original_buffer_id2);

  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id1);
  vxcore_string_free(file_id2);
  vxcore_string_free(src_folder_id);
  vxcore_string_free(dest_folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_move_folder_updates_paths"));
  std::cout << "  ✓ test_buffer_move_folder_updates_paths passed" << std::endl;
  return 0;
}

int test_buffer_move_no_affect_other_buffers() {
  std::cout << "  Running test_buffer_move_no_affect_other_buffers..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_move_no_affect_other"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_move_no_affect_other").c_str(),
                               "{\"name\":\"Move Isolation Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create folder "a" with file "a/file1.md"
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "a", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id1 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "a", "file1.md", &file_id1);
  ASSERT_EQ(err, VXCORE_OK);

  // Create file in root "file2.md"
  char *file_id2 = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "file2.md", &file_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffers for both
  char *buffer_id1 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "a/file1.md", &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);

  char *buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "file2.md", &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Move only file1 from "a/file1.md" to root
  err = vxcore_node_move(ctx, notebook_id, "a/file1.md", ".");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify moved buffer path == "file1.md"
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id1, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data1 = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data1["filePath"].get<std::string>(), std::string("file1.md"));
  vxcore_string_free(buffer_json);

  // Verify other buffer path == "file2.md" (unchanged)
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id2, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data2 = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data2["filePath"].get<std::string>(), std::string("file2.md"));
  vxcore_string_free(buffer_json);

  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id1);
  vxcore_string_free(file_id2);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_move_no_affect_other"));
  std::cout << "  ✓ test_buffer_move_no_affect_other_buffers passed" << std::endl;
  return 0;
}

int test_buffer_move_provider_functional() {
  std::cout << "  Running test_buffer_move_provider_functional..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_move_provider"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_move_provider").c_str(),
                               "{\"name\":\"Provider Move Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create folder "from" and file "from/note.md"
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "from", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "from", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer for "from/note.md"
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "from/note.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Verify initial filePath
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("from/note.md"));
  vxcore_string_free(buffer_json);

  // Move file from "from/note.md" to root
  err = vxcore_node_move(ctx, notebook_id, "from/note.md", ".");
  ASSERT_EQ(err, VXCORE_OK);

  // Verify buffer filePath updated
  buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("note.md"));
  vxcore_string_free(buffer_json);

  // Insert asset after move — proves provider path was updated
  const uint8_t asset_data[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  char *relative_path = nullptr;
  err = vxcore_buffer_insert_asset_raw(ctx, buffer_id, "test.png", asset_data, sizeof(asset_data),
                                       &relative_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(relative_path);

  // Verify asset path format
  std::string rel_path(relative_path);
  ASSERT_TRUE(rel_path.find("vx_assets") != std::string::npos);
  ASSERT_TRUE(rel_path.find("test.png") != std::string::npos);

  // Verify the asset file exists on disk
  std::string notebook_root = get_test_path("test_buffer_move_provider");
  std::string asset_abs_path = notebook_root + "/" + rel_path;
  ASSERT_TRUE(path_exists(asset_abs_path));

  vxcore_string_free(relative_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_move_provider"));
  std::cout << "  ✓ test_buffer_move_provider_functional passed" << std::endl;
  return 0;
}

// ============ Buffer Resource Base Path Tests ============

int test_buffer_get_resource_base_path() {
  std::cout << "  Running test_buffer_get_resource_base_path..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_resource_base"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_resource_base").c_str(),
                               "{\"name\":\"Resource Base Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a test file at root level
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get resource base path
  char *base_path = nullptr;
  err = vxcore_buffer_get_resource_base_path(ctx, buffer_id, &base_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(base_path);

  // For a root-level file, the resource base path should be the notebook root
  std::string base_str = normalize_path(base_path);
  std::string notebook_root = normalize_path(get_test_path("test_buffer_resource_base"));
  ASSERT_EQ(base_str, notebook_root);

  vxcore_string_free(base_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_resource_base"));
  std::cout << "  ✓ test_buffer_get_resource_base_path passed" << std::endl;
  return 0;
}

int test_buffer_get_resource_base_path_subfolder() {
  std::cout << "  Running test_buffer_get_resource_base_path_subfolder..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_resource_sub"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("test_buffer_resource_sub").c_str(),
                               "{\"name\":\"Resource Sub Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a subfolder and file
  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "docs", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, "docs", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open buffer
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "docs/note.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get resource base path
  char *base_path = nullptr;
  err = vxcore_buffer_get_resource_base_path(ctx, buffer_id, &base_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(base_path);

  // For a file in docs/, the resource base path should be notebook_root/docs
  std::string base_str = normalize_path(base_path);
  std::string expected = normalize_path(get_test_path("test_buffer_resource_sub") + "/docs");
  ASSERT_EQ(base_str, expected);

  vxcore_string_free(base_path);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_resource_sub"));
  std::cout << "  ✓ test_buffer_get_resource_base_path_subfolder passed" << std::endl;
  return 0;
}

int test_buffer_get_resource_base_path_external() {
  std::cout << "  Running test_buffer_get_resource_base_path_external..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_resource_ext"));
  create_directory(get_test_path("test_buffer_resource_ext"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Create an external file
  std::string ext_file_path = get_test_path("test_buffer_resource_ext") + "/notes.md";
  write_file(ext_file_path, "# External Notes\n");

  // Open buffer for external file (notebook_id = NULL)
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, ext_file_path.c_str(), &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Get resource base path
  char *base_path = nullptr;
  err = vxcore_buffer_get_resource_base_path(ctx, buffer_id, &base_path);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(base_path);

  // For an external file, the resource base path should be the file's parent directory
  std::string base_str = normalize_path(base_path);
  std::string expected = normalize_path(get_test_path("test_buffer_resource_ext"));
  ASSERT_EQ(base_str, expected);

  vxcore_string_free(base_path);
  vxcore_string_free(buffer_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_resource_ext"));
  std::cout << "  ✓ test_buffer_get_resource_base_path_external passed" << std::endl;
  return 0;
}

// ============ Buffer Auto-Resolve Tests ============

int test_buffer_open_auto_resolve_notebook() {
  std::cout << "  Running test_buffer_open_auto_resolve_notebook..." << std::endl;
  cleanup_test_dir(get_test_path("buf_auto_resolve"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("buf_auto_resolve").c_str(),
                               "{\"name\":\"Auto Resolve Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "auto_test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Build absolute path to the file inside the notebook
  std::string abs_path = normalize_path(get_test_path("buf_auto_resolve") + "/auto_test.md");

  // Open buffer with absolute path and NULL notebook_id
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, abs_path.c_str(), &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);
  ASSERT_NE(std::string(buffer_id), std::string(""));

  // Verify buffer was resolved to notebook context
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_json);

  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["notebookId"].get<std::string>(), std::string(notebook_id));
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("auto_test.md"));

  vxcore_string_free(buffer_json);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("buf_auto_resolve"));
  std::cout << "  ✓ test_buffer_open_auto_resolve_notebook passed" << std::endl;
  return 0;
}

int test_buffer_open_auto_resolve_dedup() {
  std::cout << "  Running test_buffer_open_auto_resolve_dedup..." << std::endl;
  cleanup_test_dir(get_test_path("buf_auto_dedup"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("buf_auto_dedup").c_str(),
                               "{\"name\":\"Auto Dedup Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "dedup_test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  std::string abs_path = normalize_path(get_test_path("buf_auto_dedup") + "/dedup_test.md");

  // Open buffer via absolute path (nullptr notebook_id)
  char *buffer_id1 = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, abs_path.c_str(), &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id1);

  // Open buffer via relative path (with notebook_id)
  char *buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "dedup_test.md", &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id2);

  // Same buffer — IDs must match
  ASSERT_EQ(std::string(buffer_id1), std::string(buffer_id2));

  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("buf_auto_dedup"));

  // Reverse order: relative first, then absolute
  cleanup_test_dir(get_test_path("buf_auto_dedup2"));

  err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("buf_auto_dedup2").c_str(),
                               "{\"name\":\"Auto Dedup Test 2\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "dedup_test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Open relative first
  buffer_id1 = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "dedup_test.md", &buffer_id1);
  ASSERT_EQ(err, VXCORE_OK);

  // Open absolute second
  std::string abs_path2 = normalize_path(get_test_path("buf_auto_dedup2") + "/dedup_test.md");
  buffer_id2 = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, abs_path2.c_str(), &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);

  // Same buffer — IDs must match
  ASSERT_EQ(std::string(buffer_id1), std::string(buffer_id2));

  vxcore_string_free(buffer_id1);
  vxcore_string_free(buffer_id2);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("buf_auto_dedup2"));

  std::cout << "  ✓ test_buffer_open_auto_resolve_dedup passed" << std::endl;
  return 0;
}

int test_buffer_open_auto_resolve_not_in_notebook() {
  std::cout << "  Running test_buffer_open_auto_resolve_not_in_notebook..." << std::endl;
  cleanup_test_dir(get_test_path("buf_auto_outside_nb"));
  cleanup_test_dir(get_test_path("buf_external_outside"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a notebook at one path
  char *notebook_id = nullptr;
  err =
      vxcore_notebook_create(ctx, get_test_path("buf_auto_outside_nb").c_str(),
                             "{\"name\":\"Outside Test\"}", VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create a file outside the notebook
  create_directory(get_test_path("buf_external_outside"));
  std::string outside_path = normalize_path(get_test_path("buf_external_outside") + "/external.md");
  write_file(outside_path, "external content");

  // Open buffer with absolute path to external file, nullptr notebook_id
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, outside_path.c_str(), &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);
  ASSERT_NE(std::string(buffer_id), std::string(""));

  // Verify it's an external buffer (no notebook association)
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_json);

  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["notebookId"].get<std::string>(), std::string(""));
  // filePath should be the absolute path (normalized)
  ASSERT_EQ(normalize_path(buf_data["filePath"].get<std::string>()), outside_path);

  vxcore_string_free(buffer_json);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("buf_auto_outside_nb"));
  cleanup_test_dir(get_test_path("buf_external_outside"));
  std::cout << "  ✓ test_buffer_open_auto_resolve_not_in_notebook passed" << std::endl;
  return 0;
}

int test_buffer_open_auto_resolve_unindexed_file() {
  std::cout << "  Running test_buffer_open_auto_resolve_unindexed_file..." << std::endl;
  cleanup_test_dir(get_test_path("buf_auto_unindexed"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("buf_auto_unindexed").c_str(),
                               "{\"name\":\"Unindexed Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Write a file directly on disk inside notebook root (NOT through vxcore API)
  write_file(get_test_path("buf_auto_unindexed") + "/unindexed.md", "unindexed content");

  // Build absolute path
  std::string abs_path = normalize_path(get_test_path("buf_auto_unindexed") + "/unindexed.md");

  // Open buffer with absolute path, nullptr notebook_id
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, nullptr, abs_path.c_str(), &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  // Verify buffer was resolved to notebook context with relative path
  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_json);

  nlohmann::json buf_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buf_data["notebookId"].get<std::string>(), std::string(notebook_id));
  ASSERT_EQ(buf_data["filePath"].get<std::string>(), std::string("unindexed.md"));

  // Verify content can be read (buffer works despite file being unindexed)
  const void *content_ptr = nullptr;
  size_t content_size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(content_ptr);
  std::string retrieved(static_cast<const char *>(content_ptr), content_size);
  ASSERT_EQ(retrieved, std::string("unindexed content"));
  ASSERT_TRUE(buf_data.at("canSave").get<bool>());
  ASSERT_TRUE(buf_data.at("canReload").get<bool>());

  // Body persistence must not depend on a cached metadata/attachment provider.
  const std::string changed("updated\0unindexed", 17);
  ASSERT_EQ(vxcore_buffer_set_content_raw(ctx, buffer_id, changed.data(), changed.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(ctx, buffer_id), VXCORE_OK);
  ASSERT_EQ(read_file_content(abs_path), changed);
  write_file(abs_path, "reloaded unindexed");
  ASSERT_EQ(vxcore_buffer_reload(ctx, buffer_id), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_content_raw(ctx, buffer_id, &content_ptr, &content_size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(content_ptr), content_size),
            "reloaded unindexed");
  EncryptionTestString asset;
  ASSERT_EQ(vxcore_buffer_get_assets_folder(ctx, buffer_id, &asset.value), VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(asset.value);

  // The metadata-free path still enforces notebook write policy and detects ciphertext.
  ASSERT_EQ(vxcore_notebook_set_read_only(ctx, notebook_id, true), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(ctx, buffer_id), VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(read_file_content(abs_path), "reloaded unindexed");
  ASSERT_EQ(vxcore_notebook_set_read_only(ctx, notebook_id, false), VXCORE_OK);
  const std::string ciphertext("VNOTEE1\0unindexed", 17);
  write_file(abs_path, ciphertext);
  ASSERT_EQ(vxcore_buffer_reload(ctx, buffer_id), VXCORE_ERR_ENCRYPTION_FORMAT);
  ASSERT_EQ(vxcore_buffer_save(ctx, buffer_id), VXCORE_ERR_ENCRYPTION_FORMAT);
  ASSERT_EQ(read_file_content(abs_path), ciphertext);

  vxcore_string_free(buffer_json);
  vxcore_string_free(buffer_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("buf_auto_unindexed"));
  std::cout << "  ✓ test_buffer_open_auto_resolve_unindexed_file passed" << std::endl;
  return 0;
}

int test_buffer_open_by_node_id() {
  std::cout << "  Running test_buffer_open_by_node_id..." << std::endl;
  cleanup_test_dir(get_test_path("buf_open_by_node_id"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  err = vxcore_notebook_create(ctx, get_test_path("buf_open_by_node_id").c_str(),
                               "{\"name\":\"Open By Node ID Test\"}", VXCORE_NOTEBOOK_BUNDLED,
                               &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "node_id_test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *folder_id = nullptr;
  err = vxcore_folder_create(ctx, notebook_id, ".", "folder_node", &folder_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Happy path.
  char *buffer_id = nullptr;
  err = vxcore_buffer_open_by_node_id(ctx, file_id, &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id);

  char *buffer_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buffer_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_json);

  nlohmann::json buffer_data = nlohmann::json::parse(buffer_json);
  ASSERT_EQ(buffer_data["notebookId"].get<std::string>(), std::string(notebook_id));
  ASSERT_EQ(buffer_data["filePath"].get<std::string>(), std::string("node_id_test.md"));

  // Not found.
  char *missing_buffer_id = nullptr;
  err = vxcore_buffer_open_by_node_id(ctx, "nonexistent-uuid", &missing_buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(missing_buffer_id);

  // Folder UUID should not open as a buffer.
  err = vxcore_buffer_open_by_node_id(ctx, folder_id, &missing_buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(missing_buffer_id);

  // Null pointer args.
  err = vxcore_buffer_open_by_node_id(nullptr, file_id, &missing_buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_buffer_open_by_node_id(ctx, nullptr, &missing_buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_buffer_open_by_node_id(ctx, file_id, nullptr);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  // Dedup.
  char *buffer_id2 = nullptr;
  err = vxcore_buffer_open_by_node_id(ctx, file_id, &buffer_id2);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(buffer_id2);
  ASSERT_EQ(std::string(buffer_id), std::string(buffer_id2));

  // Not initialized.
  VxCoreContextHandle ctx_no_notebook = nullptr;
  err = vxcore_context_create(nullptr, &ctx_no_notebook);
  ASSERT_EQ(err, VXCORE_OK);
  auto *vctx_no_notebook = reinterpret_cast<vxcore::VxCoreContext *>(ctx_no_notebook);
  (void)vctx_no_notebook->notebook_manager.release();  // leak ok in test

  char *uninitialized_buffer_id = reinterpret_cast<char *>(1);
  err = vxcore_buffer_open_by_node_id(ctx_no_notebook, file_id, &uninitialized_buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NOT_INITIALIZED);
  ASSERT_NULL(uninitialized_buffer_id);
  vxcore_context_destroy(ctx_no_notebook);

  VxCoreContextHandle ctx_no_buffer = nullptr;
  err = vxcore_context_create(nullptr, &ctx_no_buffer);
  ASSERT_EQ(err, VXCORE_OK);
  auto *vctx_no_buffer = reinterpret_cast<vxcore::VxCoreContext *>(ctx_no_buffer);
  (void)vctx_no_buffer->buffer_manager.release();  // leak ok in test

  uninitialized_buffer_id = reinterpret_cast<char *>(1);
  err = vxcore_buffer_open_by_node_id(ctx_no_buffer, file_id, &uninitialized_buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NOT_INITIALIZED);
  ASSERT_NULL(uninitialized_buffer_id);
  vxcore_context_destroy(ctx_no_buffer);

  vxcore_string_free(buffer_id2);
  vxcore_string_free(buffer_json);
  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(folder_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("buf_open_by_node_id"));
  std::cout << "  ✓ test_buffer_open_by_node_id passed" << std::endl;
  return 0;
}

int test_virtual_buffer_open() {
  std::cout << "  Running test_virtual_buffer_open..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id);

  char *list_json = nullptr;
  err = vxcore_buffer_list(ctx, &list_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(list_json);

  nlohmann::json buffer_list = nlohmann::json::parse(list_json);
  ASSERT(buffer_list.is_array());

  bool found = false;
  for (const auto &buf : buffer_list) {
    if (buf.contains("id") && buf["id"].is_string() && buf["id"].get<std::string>() == id) {
      found = true;
      break;
    }
  }
  ASSERT_TRUE(found);

  vxcore_string_free(list_json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_open passed" << std::endl;
  return 0;
}

int test_virtual_buffer_save_noop() {
  std::cout << "  Running test_virtual_buffer_save_noop..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id);

  err = vxcore_buffer_save(ctx, id);
  ASSERT_EQ(err, VXCORE_OK);

  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_save_noop passed" << std::endl;
  return 0;
}

int test_virtual_buffer_content_empty() {
  std::cout << "  Running test_virtual_buffer_content_empty..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id);

  char *content_json = nullptr;
  err = vxcore_buffer_get_content(ctx, id, &content_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(content_json);

  nlohmann::json content_data = nlohmann::json::parse(content_json);
  ASSERT(content_data.contains("content"));
  std::vector<uint8_t> decoded = test_base64_decode(content_data["content"].get<std::string>());
  ASSERT_TRUE(decoded.empty());

  vxcore_string_free(content_json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_content_empty passed" << std::endl;
  return 0;
}

int test_virtual_buffer_state_normal() {
  std::cout << "  Running test_virtual_buffer_state_normal..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id);

  char *json = nullptr;
  err = vxcore_buffer_get(ctx, id, &json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json);

  nlohmann::json buffer_data = nlohmann::json::parse(json);
  ASSERT(buffer_data.contains("state"));
  ASSERT_EQ(buffer_data["state"].get<int>(), 0);

  vxcore_string_free(json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_state_normal passed" << std::endl;
  return 0;
}

int test_virtual_buffer_close() {
  std::cout << "  Running test_virtual_buffer_close..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id);

  err = vxcore_buffer_close(ctx, id);
  ASSERT_EQ(err, VXCORE_OK);

  char *list_json = nullptr;
  err = vxcore_buffer_list(ctx, &list_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(list_json);

  nlohmann::json buffer_list = nlohmann::json::parse(list_json);
  ASSERT(buffer_list.is_array());
  for (const auto &buf : buffer_list) {
    if (buf.contains("id") && buf["id"].is_string()) {
      ASSERT_NE(buf["id"].get<std::string>(), std::string(id));
    }
  }

  vxcore_string_free(list_json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_close passed" << std::endl;
  return 0;
}

int test_virtual_buffer_dedup() {
  std::cout << "  Running test_virtual_buffer_dedup..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id1 = nullptr;
  char *id2 = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id1);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id1);
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id2);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id2);
  ASSERT_EQ(std::string(id1), std::string(id2));

  vxcore_string_free(id2);
  vxcore_string_free(id1);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_dedup passed" << std::endl;
  return 0;
}

int test_virtual_buffer_not_in_session() {
  std::cout << "  Running test_virtual_buffer_not_in_session..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open_virtual(ctx, "vx://settings", &id);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(id);

  char *session_json = nullptr;
  err = vxcore_context_get_session_config(ctx, &session_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(session_json);

  nlohmann::json session = nlohmann::json::parse(session_json);
  if (session.contains("buffers") && session["buffers"].is_array()) {
    for (const auto &buf : session["buffers"]) {
      if (buf.is_object()) {
        ASSERT_NE(buf.value("id", ""), std::string(id));
      }
    }
  }

  vxcore_string_free(session_json);
  vxcore_string_free(id);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_not_in_session passed" << std::endl;
  return 0;
}

int test_virtual_buffer_rejected_by_regular_open() {
  std::cout << "  Running test_virtual_buffer_rejected_by_regular_open..." << std::endl;

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *id = nullptr;
  err = vxcore_buffer_open(ctx, "", "vx://settings", &id);
  ASSERT_NE(err, VXCORE_OK);

  if (id) {
    vxcore_string_free(id);
  }
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_virtual_buffer_rejected_by_regular_open passed" << std::endl;
  return 0;
}

int test_buffer_check_external_changes() {
  std::cout << "  Running test_buffer_check_external_changes..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_ext_changes"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_ext_changes");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"ExtChange Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create file and open buffer
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "test.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);

  std::string file_path = notebook_path + "/test.md";
  create_test_file(file_path, "Initial content");

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "test.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Reload to establish baseline (file_create + create_test_file may cause mismatch)
  err = vxcore_buffer_reload(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify state is NORMAL after reload
  VxCoreBufferState state;
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // Check external changes when nothing changed - should stay NORMAL
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // Modify file externally (sleep for mtime granularity)
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  create_test_file(file_path, "Externally modified content");

  // Check external changes - should detect FILE_CHANGED
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_FILE_CHANGED);

  // Reload buffer - should reset to NORMAL
  err = vxcore_buffer_reload(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // Delete file externally
  std::filesystem::remove(std::filesystem::path(file_path));

  // Check external changes - should detect FILE_MISSING
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_FILE_MISSING);

  // Test error cases
  err = vxcore_buffer_check_external_changes(nullptr, buffer_id);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_buffer_check_external_changes(ctx, nullptr);
  ASSERT_EQ(err, VXCORE_ERR_NULL_POINTER);

  err = vxcore_buffer_check_external_changes(ctx, "nonexistent-id");
  ASSERT_EQ(err, VXCORE_ERR_BUFFER_NOT_FOUND);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_ext_changes"));
  std::cout << "  ✓ test_buffer_check_external_changes passed" << std::endl;
  return 0;
}

int test_buffer_check_external_changes_unloaded() {
  std::cout << "  Running test_buffer_check_external_changes_unloaded..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_ext_unloaded"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_ext_unloaded");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Unloaded Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Create file with content on disk
  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "lazy.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  std::string file_path = notebook_path + "/lazy.md";
  create_test_file(file_path, "Lazy content");

  // Open buffer (lazy — DO NOT read content or reload)
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "lazy.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Verify content_loaded == false (buffer not yet loaded from disk)
  char *buf_json = nullptr;
  err = vxcore_buffer_get(ctx, buffer_id, &buf_json);
  ASSERT_EQ(err, VXCORE_OK);
  auto j = nlohmann::json::parse(buf_json);
  ASSERT_FALSE(j.value("contentLoaded", true));
  vxcore_string_free(buf_json);

  // Check external changes — should NOT detect FILE_CHANGED for unloaded buffer
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  VxCoreBufferState state;
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);  // Bug 1 fix: NOT FILE_CHANGED

  // Now trigger lazy load by reading content
  const void *data = nullptr;
  size_t size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &data, &size);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_TRUE(size > 0);

  // Verify content_loaded == true now
  err = vxcore_buffer_get(ctx, buffer_id, &buf_json);
  ASSERT_EQ(err, VXCORE_OK);
  j = nlohmann::json::parse(buf_json);
  ASSERT_TRUE(j.value("contentLoaded", false));
  vxcore_string_free(buf_json);

  // Modify file on disk
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  create_test_file(file_path, "Externally modified lazy content");

  // Check external changes — SHOULD detect FILE_CHANGED now (content was loaded)
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_FILE_CHANGED);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_ext_unloaded"));
  std::cout << "  ✓ test_buffer_check_external_changes_unloaded passed" << std::endl;
  return 0;
}

int test_buffer_mtime_no_jitter() {
  std::cout << "  Running test_buffer_mtime_no_jitter..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_mtime_jitter"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_mtime_jitter");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Jitter Test\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "stable.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  std::string file_path = notebook_path + "/stable.md";
  create_test_file(file_path, "Stable content that never changes");

  // Open buffer and load content (establishes baseline mtime)
  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "stable.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Trigger content load
  const void *data = nullptr;
  size_t size = 0;
  err = vxcore_buffer_get_content_raw(ctx, buffer_id, &data, &size);
  ASSERT_EQ(err, VXCORE_OK);

  // Check external changes 100 times — should NEVER detect FILE_CHANGED
  for (int i = 0; i < 100; i++) {
    err = vxcore_buffer_check_external_changes(ctx, buffer_id);
    ASSERT_EQ(err, VXCORE_OK);
    VxCoreBufferState state;
    err = vxcore_buffer_get_state(ctx, buffer_id, &state);
    ASSERT_EQ(err, VXCORE_OK);
    if (state != VXCORE_BUFFER_NORMAL) {
      std::cerr << "  FAIL: Jitter detected at iteration " << i << " state=" << state << std::endl;
      return 1;
    }
  }

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_mtime_jitter"));
  std::cout << "  ✓ test_buffer_mtime_no_jitter passed" << std::endl;
  return 0;
}

// Content-aware external-change detection: a bare mtime bump with identical
// (or EOL-only-different) content must NOT be reported as FILE_CHANGED.
int test_buffer_external_change_content_aware() {
  std::cout << "  Running test_buffer_external_change_content_aware..." << std::endl;
  cleanup_test_dir(get_test_path("test_buffer_ext_content"));

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *notebook_id = nullptr;
  std::string notebook_path = get_test_path("test_buffer_ext_content");
  err = vxcore_notebook_create(ctx, notebook_path.c_str(), "{\"name\":\"Content Aware\"}",
                               VXCORE_NOTEBOOK_BUNDLED, &notebook_id);
  ASSERT_EQ(err, VXCORE_OK);

  char *file_id = nullptr;
  err = vxcore_file_create(ctx, notebook_id, ".", "note.md", &file_id);
  ASSERT_EQ(err, VXCORE_OK);
  std::string file_path = notebook_path + "/note.md";
  create_test_file(file_path, "line1\nline2\nline3");

  char *buffer_id = nullptr;
  err = vxcore_buffer_open(ctx, notebook_id, "note.md", &buffer_id);
  ASSERT_EQ(err, VXCORE_OK);

  // Establish baseline (content_ loaded, last_modified_time_ stamped).
  err = vxcore_buffer_reload(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  VxCoreBufferState state;
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // (b) Rewrite the SAME content with a fresh mtime -> benign, stays NORMAL.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  create_test_file(file_path, "line1\nline2\nline3");
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // Stamp must have been refreshed: a second check sees no change, stays NORMAL.
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // (c)/(e) Rewrite with CRLF line endings (different bytes AND different size)
  // but identical logical content -> benign, stays NORMAL.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  create_test_file(file_path, "line1\r\nline2\r\nline3");
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_NORMAL);

  // (d) Rewrite with genuinely different content -> FILE_CHANGED.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  create_test_file(file_path, "line1\nTOTALLY DIFFERENT\nline3");
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_FILE_CHANGED);

  // A real change must keep flagging (stamp NOT refreshed) until resolved.
  err = vxcore_buffer_check_external_changes(ctx, buffer_id);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_buffer_get_state(ctx, buffer_id, &state);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_EQ(state, VXCORE_BUFFER_FILE_CHANGED);

  vxcore_string_free(buffer_id);
  vxcore_string_free(file_id);
  vxcore_string_free(notebook_id);
  vxcore_context_destroy(ctx);
  cleanup_test_dir(get_test_path("test_buffer_ext_content"));
  std::cout << "  ✓ test_buffer_external_change_content_aware passed" << std::endl;
  return 0;
}

int test_encryption_rejects_invalid_initialization_marker() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  auto config = nlohmann::json::parse(read_file_content(fixture.config_path()));
  const auto valid = config;
  const std::vector<nlohmann::json> invalid = {nullptr, "false", 0, nlohmann::json::array(),
                                               nlohmann::json::object()};
  for (const auto &marker : invalid) {
    config["encryptionInitialized"] = marker;
    const auto bytes = config.dump();
    write_file(fixture.config_path(), bytes);
    const auto before = encryption_file_tree(fixture.path);
    EncryptionTestString status;
    ASSERT_EQ(vxcore_encryption_get_status(context, notebook, nullptr, &status.value),
              VXCORE_ERR_ENCRYPTION_FORMAT);
    ASSERT_NULL(status.value);
    ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook, true),
              VXCORE_ERR_ENCRYPTION_FORMAT);
    VxCoreEncryptionSetupHandle setup = nullptr;
    ASSERT_EQ(
        vxcore_encryption_prepare_notebook(context, notebook, nullptr, kEncryptionPassword.data(),
                                           kEncryptionPassword.size(), &setup),
        VXCORE_ERR_ENCRYPTION_FORMAT);
    ASSERT_NULL(setup);
    ASSERT_EQ(vxcore_notebook_update_config(context, notebook, bytes.c_str()),
              VXCORE_ERR_JSON_PARSE);
    // Omitting the bad field in an ordinary edit cannot erase on-disk corruption.
    ASSERT_EQ(vxcore_notebook_update_config(context, notebook, valid.dump().c_str()),
              VXCORE_ERR_JSON_PARSE);
    ASSERT(encryption_file_tree(fixture.path) == before);
  }
  ASSERT_EQ(vxcore_notebook_close(context, notebook), VXCORE_OK);
  EncryptionTestString rejected;
  ASSERT_EQ(vxcore_notebook_open(context, fixture.path.c_str(), &rejected.value),
            VXCORE_ERR_JSON_PARSE);
  ASSERT_NULL(rejected.value);
  write_file(fixture.config_path(), valid.dump());
  ASSERT_EQ(vxcore_notebook_open(context, fixture.path.c_str(), &rejected.value), VXCORE_OK);
  return 0;
}

int test_encryption_existing_key_reconciliation_is_explicit() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto key_bytes = read_file_content(fixture.key_path());
  auto config = nlohmann::json::parse(read_file_content(fixture.config_path()));
  config.erase("encryptionInitialized");
  config["name"] = "Fresh disk name";
  config["futureSetting"] = {{"preserve", true}};
  write_file(fixture.config_path(), config.dump());
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  const auto before = encryption_file_tree(fixture.path);
  auto status = encryption_status(context, notebook);
  ASSERT(status.at("initialized") == true);
  ASSERT(status.at("encryptionInitialized").is_null());
  ASSERT(status.at("unlocked") == false);
  ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook, kEncryptionPassword.data(),
                                              kEncryptionPassword.size()),
            VXCORE_OK);
  status = encryption_status(context, notebook);
  ASSERT(status.at("unlocked") == true);
  ASSERT(status.at("encryptionInitialized").is_null());
  ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook, false), VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook, true), VXCORE_ERR_READ_ONLY);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);
  // Writable unlock is read-only too. Only the explicit reconcile call migrates.
  ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook, kEncryptionPassword.data(),
                                              kEncryptionPassword.size()),
            VXCORE_OK);
  ASSERT(encryption_file_tree(fixture.path) == before);
  int changes = 0;
  const auto count_changes =
      +[](const char *, const char *, void *userdata) { ++*static_cast<int *>(userdata); };
  ASSERT_EQ(vxcore_on_event(context, "notebook.config_changed", count_changes, &changes),
            VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook, false), VXCORE_OK);
  ASSERT_EQ(changes, 1);
  config["encryptionInitialized"] = true;
  ASSERT(nlohmann::json::parse(read_file_content(fixture.config_path())) == config);
  ASSERT_EQ(read_file_content(fixture.key_path()), key_bytes);
  const auto reconciled = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook, false), VXCORE_OK);
  ASSERT_EQ(changes, 1);
  ASSERT(encryption_file_tree(fixture.path) == reconciled);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);
  config["encryptionInitialized"] = false;
  write_file(fixture.config_path(), config.dump());
  ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook, false), VXCORE_OK);
  ASSERT_EQ(changes, 2);
  ASSERT(encryption_status(context, notebook).at("encryptionInitialized") == true);
  ASSERT_EQ(vxcore_off_event(context, "notebook.config_changed", count_changes), VXCORE_OK);
  return 0;
}

int test_encryption_cached_unlock_keeps_legacy_marker_unknown() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString sibling;
  const auto sibling_path = get_test_path("legacy_cached_sibling");
  ASSERT_EQ(vxcore_notebook_create(context, sibling_path.c_str(), "{\"name\":\"Sibling\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &sibling.value),
            VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, sibling.value, notebook), VXCORE_OK);
  const std::string body = "cached unlock body";
  EncryptionTestString note;
  ASSERT_EQ(vxcore_encryption_create_note(context, sibling.value, "", "cached.txt", "text",
                                          body.data(), body.size(), &note.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(context, sibling.value), VXCORE_OK);
  const auto config_path = sibling_path + "/vx_notebook/config.json";
  auto config = nlohmann::json::parse(read_file_content(config_path));
  config.erase("encryptionInitialized");
  write_file(config_path, config.dump());
  EncryptionTestString reopened;
  ASSERT_EQ(vxcore_notebook_open_ex(context, sibling_path.c_str(), "{\"readOnly\":true}",
                                    &reopened.value),
            VXCORE_OK);
  const auto before = encryption_file_tree(sibling_path);
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open(context, reopened.value, "cached.txt.vne", &buffer.value),
            VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  const auto status = encryption_status(context, reopened.value);
  ASSERT(status.at("initialized") == true);
  ASSERT(status.at("unlocked") == true);
  ASSERT(status.at("encryptionInitialized").is_null());
  ASSERT(encryption_file_tree(sibling_path) == before);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  return 0;
}

int test_encryption_prepare_abandon() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto before = encryption_file_tree(fixture.path);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  ASSERT(encryption_status(context, notebook_id) == expected_encryption_status(false, false));

  VxCoreEncryptionSetupHandle setup = nullptr;
  ASSERT_EQ(vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, "", 0, &setup),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(setup);
  ASSERT_EQ(
      vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, kEncryptionPassword.data(),
                                         kEncryptionPassword.size(), &setup),
      VXCORE_OK);
  ASSERT_NOT_NULL(setup);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  ASSERT(encryption_status(context, notebook_id) == expected_encryption_status(false, false));

  vxcore_encryption_free_setup(context, setup);
  vxcore_encryption_free_setup(context, nullptr);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, setup), VXCORE_ERR_INVALID_PARAM);
  return 0;
}

int test_encryption_commit_and_existing_key() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  EncryptionTestGitRepository repository;
  ASSERT_EQ(git_repository_init(&repository.value, fixture.path.c_str(), 0), 0);
  // A formerly correct rule followed by an override must not fool initialization.
  const std::string original_attributes =
      "# Keep user attributes\r\n*.md eol=lf\r\n*.vne -text -diff -merge\r\n"
      "*.vne text diff merge\r\n*.custom filter=keep";
  const auto attributes_path = fixture.path + "/.gitattributes";
  write_file(attributes_path, original_attributes);
  const auto before = encryption_file_tree(fixture.path);
  VxCoreEncryptionSetupHandle first = nullptr;
  VxCoreEncryptionSetupHandle competing = nullptr;
  ASSERT_EQ(
      vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, kEncryptionPassword.data(),
                                         kEncryptionPassword.size(), &first),
      VXCORE_OK);
  ASSERT_EQ(
      vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, kEncryptionPassword.data(),
                                         kEncryptionPassword.size(), &competing),
      VXCORE_OK);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, first), VXCORE_OK);
  ASSERT_FALSE(path_exists(fixture.key_path()));
  ASSERT_EQ(read_file_content(fixture.config_path()), before.at("vx_notebook/config.json"));
  const auto status = encryption_status(context, notebook_id);
  const auto vault_id = status.at("vaultId").get<std::string>();
  ASSERT(status == expected_encryption_status(true, true, vault_id));
  ASSERT_EQ(read_file_content(attributes_path).substr(0, original_attributes.size()),
            original_attributes);
  ASSERT_EQ(assert_binary_encryption_attributes(repository.value), 0);

  ASSERT_EQ(vxcore_encryption_commit_notebook(context, first), VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  const auto committed = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, competing), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, competing), VXCORE_ERR_INVALID_PARAM);
  ASSERT(encryption_file_tree(fixture.path) == committed);
  ASSERT(encryption_status(context, notebook_id).at("vaultId") != vault_id);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT(encryption_status(context, notebook_id) == expected_encryption_status(false, false));
  return 0;
}

int test_encryption_setup_context_ownership() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  const auto before = encryption_file_tree(fixture.path);
  EncryptionTestContext other;
  ASSERT_EQ(vxcore_context_create(nullptr, &other.value), VXCORE_OK);
  VxCoreEncryptionSetupHandle setup = nullptr;
  ASSERT_EQ(
      vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, kEncryptionPassword.data(),
                                         kEncryptionPassword.size(), &setup),
      VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_commit_notebook(other.value, setup), VXCORE_ERR_INVALID_PARAM);
  vxcore_encryption_free_setup(other.value, setup);
  ASSERT_EQ(vxcore_encryption_lock_all(other.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, setup), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);

  EncryptionTestString abandoned_id;
  const auto abandoned_path = get_test_path("abandoned");
  ASSERT_EQ(vxcore_notebook_create(other.value, abandoned_path.c_str(), "{\"name\":\"Abandoned\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &abandoned_id.value),
            VXCORE_OK);
  const auto abandoned_before = encryption_file_tree(abandoned_path);
  ASSERT_EQ(vxcore_encryption_prepare_notebook(other.value, abandoned_id.value, nullptr,
                                               kEncryptionPassword.data(),
                                               kEncryptionPassword.size(), &setup),
            VXCORE_OK);
  vxcore_context_destroy(other.value);
  other.value = nullptr;
  ASSERT(encryption_file_tree(abandoned_path) == abandoned_before);
  ASSERT_EQ(vxcore_context_create(nullptr, &other.value), VXCORE_OK);
  EncryptionTestString reopened_id;
  ASSERT_EQ(vxcore_notebook_open(other.value, abandoned_path.c_str(), &reopened_id.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(other.value), VXCORE_OK);
  ASSERT(encryption_status(other.value, reopened_id.value) ==
         expected_encryption_status(false, false));
  return 0;
}

int test_encryption_read_only_transitions() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  const auto before = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook_id, true), VXCORE_OK);
  VxCoreEncryptionSetupHandle setup = nullptr;
  ASSERT_EQ(
      vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, kEncryptionPassword.data(),
                                         kEncryptionPassword.size(), &setup),
      VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(setup);
  ASSERT(encryption_file_tree(fixture.path) == before);

  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook_id, false), VXCORE_OK);
  ASSERT_EQ(
      vxcore_encryption_prepare_notebook(context, notebook_id, nullptr, kEncryptionPassword.data(),
                                         kEncryptionPassword.size(), &setup),
      VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook_id, true), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, setup), VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(vxcore_encryption_commit_notebook(context, setup), VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT(encryption_file_tree(fixture.path) == before);

  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook_id, false), VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, notebook_id), VXCORE_OK);
  EncryptionTestString note;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook_id, "", "readonly.txt", "text", "body",
                                          4, &note.value),
            VXCORE_OK);
  const auto unlocked = encryption_status(context, notebook_id);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook_id, true), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto read_only_files = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook_id, "readonly.txt.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  ASSERT(encryption_status(context, notebook_id) == unlocked);
  ASSERT(encryption_file_tree(fixture.path) == read_only_files);
  return 0;
}

int test_encryption_failed_unlock_preserves_state() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString first, second;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "first.txt", "text", "first body",
                                          10, &first.value),
            VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "second.txt", "text",
                                          "second body", 11, &second.value),
            VXCORE_OK);
  const auto path = fixture.path + "/first.txt.vne";
  const auto original = read_file_content(path);
  ASSERT(encrypted_header(original).at("notebookKeyId") !=
         encrypted_header(read_file_content(fixture.path + "/second.txt.vne")).at("notebookKeyId"));
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto before = encryption_file_tree(fixture.path);
  const std::string wrong = "incorrect password";
  ASSERT_EQ(
      vxcore_encryption_unlock_note(context, notebook, "first.txt.vne", wrong.data(), wrong.size()),
      VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
  ASSERT(encryption_status(context, notebook, "first.txt.vne").at("unlocked") == false);
  ASSERT(encryption_file_tree(fixture.path) == before);
  for (const auto *name : {"first.txt.vne", "second.txt.vne"}) {
    ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, name, kEncryptionPassword.data(),
                                            kEncryptionPassword.size()),
              VXCORE_OK);
  }
  ASSERT_EQ(
      vxcore_encryption_unlock_note(context, notebook, "first.txt.vne", wrong.data(), wrong.size()),
      VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
  for (const auto *name : {"first.txt.vne", "second.txt.vne"}) {
    ASSERT(encryption_status(context, notebook, name).at("unlocked") == true);
  }
  ASSERT(encryption_file_tree(fixture.path) == before);

  // Different contexts remain simultaneously usable. A live lease blocks Lock All atomically.
  EncryptionTestString first_buffer, second_buffer;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, first.value, &first_buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, second.value, &second_buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, first_buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), "first body");
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, second_buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), "second body");
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_close(context, first_buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  ASSERT(encryption_status(context, notebook, "first.txt.vne").at("unlocked") == true);
  ASSERT_EQ(vxcore_buffer_close(context, second_buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  for (const auto *name : {"first.txt.vne", "second.txt.vne"}) {
    ASSERT(encryption_status(context, notebook, name).at("unlocked") == false);
  }

  const auto header = encrypted_header(original);
  std::vector<std::pair<std::string, VxCoreError>> malformed;
  for (const auto *field : {"wrappedMasterKey", "wrappedNotebookKey", "wrappedNoteKey"}) {
    auto damaged = header;
    auto encoded = damaged.at(field).get<std::string>();
    encoded[0] = encoded[0] == 'A' ? 'B' : 'A';
    damaged[field] = encoded;
    malformed.emplace_back(replace_encrypted_header(original, damaged.dump()),
                           VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
  }
  auto unknown = header;
  unknown["version"] = 99;
  malformed.emplace_back(replace_encrypted_header(original, unknown.dump()),
                         VXCORE_ERR_ENCRYPTION_FORMAT);
  auto downgraded = header;
  downgraded["version"] = 1;
  malformed.emplace_back(replace_encrypted_header(original, downgraded.dump()),
                         VXCORE_ERR_ENCRYPTION_FORMAT);
  auto duplicate = header.dump();
  duplicate.insert(duplicate.size() - 1, ",\"version\":2");
  malformed.emplace_back(replace_encrypted_header(original, duplicate),
                         VXCORE_ERR_ENCRYPTION_FORMAT);
  auto expensive = header;
  expensive["memlimit"] = 1073741824;
  malformed.emplace_back(replace_encrypted_header(original, expensive.dump()),
                         VXCORE_ERR_ENCRYPTION_FORMAT);
  for (const auto &entry : malformed) {
    write_file(path, entry.first);
    const auto damaged_tree = encryption_file_tree(fixture.path);
    ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "first.txt.vne",
                                            kEncryptionPassword.data(), kEncryptionPassword.size()),
              entry.second);
    ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "first.txt.vne"),
              entry.second == VXCORE_ERR_ENCRYPTION_AUTH_FAILED ? VXCORE_OK : entry.second);
    ASSERT(encryption_file_tree(fixture.path) == damaged_tree);
  }
  write_file(path, original);
  return 0;
}

int test_encryption_rejects_malformed_key_files() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto original = read_file_content(fixture.key_path());
  const auto locked = encryption_status(context, notebook_id);
  const auto valid = nlohmann::json::parse(original.substr(12));
  std::vector<std::string> malformed;
  auto unknown = valid;
  unknown["plaintextKey"] = "must not be accepted";
  malformed.push_back(encryption_key_file(unknown.dump()));
  auto duplicate = valid.dump();
  duplicate.insert(duplicate.size() - 1, ",\"version\":1");
  malformed.push_back(encryption_key_file(duplicate));
  auto excessive_kdf = valid;
  excessive_kdf["memlimit"] = 1073741824;
  malformed.push_back(encryption_key_file(excessive_kdf.dump()));
  auto noncanonical_base64 = valid;
  noncanonical_base64["salt"] = valid["salt"].get<std::string>() + "\n";
  malformed.push_back(encryption_key_file(noncanonical_base64.dump()));
  malformed.push_back(encryption_key_file(std::string(4097, ' ')));
  malformed.push_back(original.substr(0, original.size() - 1));
  for (const auto &bytes : malformed) {
    write_file(fixture.key_path(), bytes);
    ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook_id, kEncryptionPassword.data(),
                                                kEncryptionPassword.size()),
              VXCORE_ERR_ENCRYPTION_FORMAT);
    EncryptionTestString status;
    ASSERT_EQ(vxcore_encryption_get_status(context, notebook_id, nullptr, &status.value),
              VXCORE_OK);
    ASSERT(nlohmann::json::parse(status.value).at("initialized") == false);
    ASSERT_EQ(vxcore_encryption_reconcile_notebook(context, notebook_id, true),
              VXCORE_ERR_ENCRYPTION_FORMAT);
    ASSERT_EQ(read_file_content(fixture.key_path()), bytes);
    write_file(fixture.key_path(), original);
    ASSERT(encryption_status(context, notebook_id) == locked);
  }
  ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook_id, kEncryptionPassword.data(),
                                              kEncryptionPassword.size()),
            VXCORE_OK);
  return 0;
}

int test_encryption_notebook_copy_portability() {
  const auto copied_path = get_test_path("portable_notebook_copy");
  std::string expected_id, copied_note;
  {
    EncryptionFixture device_a;
    ASSERT_EQ(device_a.error, VXCORE_OK);
    const auto context = device_a.context.value;
    ASSERT_EQ(initialize_test_encryption(context, device_a.notebook_id.value), VXCORE_OK);
    EncryptionTestString first, second_id, second;
    ASSERT_EQ(vxcore_encryption_create_note(context, device_a.notebook_id.value, "", "first.txt",
                                            "text", "first", 5, &first.value),
              VXCORE_OK);
    const auto second_path = get_test_path("second_notebook");
    ASSERT_EQ(vxcore_notebook_create(context, second_path.c_str(), "{\"name\":\"Second\"}",
                                     VXCORE_NOTEBOOK_BUNDLED, &second_id.value),
              VXCORE_OK);
    ASSERT_EQ(initialize_test_encryption(context, second_id.value, device_a.notebook_id.value),
              VXCORE_OK);
    ASSERT_EQ(vxcore_encryption_create_note(context, second_id.value, "", "portable.txt", "text",
                                            "portable body", 13, &second.value),
              VXCORE_OK);
    const auto first_key = encrypted_header(read_file_content(device_a.path + "/first.txt.vne"));
    copied_note = read_file_content(second_path + "/portable.txt.vne");
    const auto second_key = encrypted_header(copied_note);
    for (const auto *field :
         {"vaultId", "kdf", "opslimit", "memlimit", "salt", "masterNonce", "wrappedMasterKey"})
      ASSERT(first_key.at(field) == second_key.at(field));
    ASSERT(first_key.at("notebookKeyId") != second_key.at("notebookKeyId"));
    ASSERT(first_key.at("wrappedNotebookKey") != second_key.at("wrappedNotebookKey"));
    ASSERT_FALSE(path_exists(second_path + "/vx_notebook/encryption.vne"));
    expected_id = second_id.value;
    ASSERT_EQ(vxcore_notebook_close(context, second_id.value), VXCORE_OK);
    std::filesystem::create_directories(utf8_to_fs_path(copied_path).parent_path());
    std::filesystem::copy(utf8_to_fs_path(second_path), utf8_to_fs_path(copied_path),
                          std::filesystem::copy_options::recursive);
  }
  // Each pass starts without any password/key cache; an unrelated corrupt vault cannot interfere.
  for (const bool corrupt_vault : {false, true}) {
    BufferTestTempDirectory device_b_directory;
    ASSERT_TRUE(device_b_directory.valid());
    if (corrupt_vault)
      write_file(copied_path + "/vx_notebook/encryption.vne", "unrelated corrupt vault");
    const auto config_path = copied_path + "/vx_notebook/config.json";
    auto config = nlohmann::json::parse(read_file_content(config_path));
    if (corrupt_vault)
      config["encryptionInitialized"] = true;
    else
      config.erase("encryptionInitialized");
    write_file(config_path, config.dump());
    EncryptionTestContext device_b;
    ASSERT_EQ(vxcore_context_create(nullptr, &device_b.value), VXCORE_OK);
    EncryptionTestString notebook_id;
    ASSERT_EQ(vxcore_notebook_open(device_b.value, copied_path.c_str(), &notebook_id.value),
              VXCORE_OK);
    ASSERT_EQ(std::string(notebook_id.value), expected_id);
    ASSERT(encryption_status(device_b.value, notebook_id.value).at("initialized") == false);
    const auto status = encryption_status(device_b.value, notebook_id.value, "portable.txt.vne");
    ASSERT(status.at("initialized") == true);
    ASSERT(status.at("unlocked") == false);
    ASSERT(status.at("version") == 2);
    const auto before = encryption_file_tree(copied_path);
    const std::string truncated(kEncryptionPassword.c_str());
    ASSERT_EQ(vxcore_encryption_unlock_note(device_b.value, notebook_id.value, "portable.txt.vne",
                                            truncated.data(), truncated.size()),
              VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
    const auto trimmed = kEncryptionPassword.substr(2, kEncryptionPassword.size() - 4);
    ASSERT_EQ(vxcore_encryption_unlock_note(device_b.value, notebook_id.value, "portable.txt.vne",
                                            trimmed.data(), trimmed.size()),
              VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
    ASSERT_EQ(vxcore_encryption_unlock_note(device_b.value, notebook_id.value, "portable.txt.vne",
                                            kEncryptionPassword.data(), kEncryptionPassword.size()),
              VXCORE_OK);
    ASSERT_EQ(vxcore_encryption_migrate_note(device_b.value, notebook_id.value, "portable.txt.vne"),
              VXCORE_OK);
    ASSERT(encryption_file_tree(copied_path) == before);
    EncryptionTestString buffer;
    ASSERT_EQ(
        vxcore_buffer_open(device_b.value, notebook_id.value, "portable.txt.vne", &buffer.value),
        VXCORE_OK);
    const void *data = nullptr;
    size_t size = 0;
    ASSERT_EQ(vxcore_buffer_get_content_raw(device_b.value, buffer.value, &data, &size), VXCORE_OK);
    ASSERT_EQ(std::string(static_cast<const char *>(data), size), "portable body");
    ASSERT_EQ(vxcore_buffer_close(device_b.value, buffer.value), VXCORE_OK);
    ASSERT_EQ(read_file_content(copied_path + "/portable.txt.vne"), copied_note);
  }
  cleanup_test_dir(copied_path);
  return 0;
}

int test_plaintext_buffer_independent_of_key_file() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  EncryptionTestString file_id;
  ASSERT_EQ(vxcore_file_create(context, notebook_id, ".", "ordinary.md", &file_id.value),
            VXCORE_OK);
  const auto note_path = fixture.path + "/ordinary.md";
  const std::string original = "Plaintext remains editable\n";
  write_file(note_path, original);
  const std::string corrupt_key = "not a valid encryption key file";
  write_file(fixture.key_path(), corrupt_key);

  for (bool unreadable : {false, true}) {
    if (unreadable) {
      std::filesystem::remove(utf8_to_fs_path(fixture.key_path()));
      // A directory at the key-file path is unopenable as a regular key file
      // on every supported platform, including privileged POSIX test runners.
      std::filesystem::create_directory(utf8_to_fs_path(fixture.key_path()));
    }
    EncryptionTestString buffer_id;
    ASSERT_EQ(vxcore_buffer_open(context, notebook_id, "ordinary.md", &buffer_id.value), VXCORE_OK);
    const void *bytes = nullptr;
    size_t size = 0;
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer_id.value, &bytes, &size), VXCORE_OK);
    const auto expected = unreadable ? "Saved despite corrupt key\n" : original;
    ASSERT_EQ(std::string(static_cast<const char *>(bytes), size), expected);
    const std::string saved =
        unreadable ? "Saved despite unreadable key\n" : "Saved despite corrupt key\n";
    ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer_id.value, saved.data(), saved.size()),
              VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_save(context, buffer_id.value), VXCORE_OK);
    ASSERT_EQ(read_file_content(note_path), saved);
    ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_reload(context, buffer_id.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer_id.value, &bytes, &size), VXCORE_OK);
    ASSERT_EQ(std::string(static_cast<const char *>(bytes), size), saved);
    ASSERT_EQ(vxcore_buffer_close(context, buffer_id.value), VXCORE_OK);
    if (unreadable)
      ASSERT(std::filesystem::is_directory(utf8_to_fs_path(fixture.key_path())));
    else
      ASSERT_EQ(read_file_content(fixture.key_path()), corrupt_key);
  }
  return 0;
}

int test_encryption_status_rejects_malformed_candidates() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook_id = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook_id), VXCORE_OK);
  EncryptionTestString suffix_id;
  ASSERT_EQ(vxcore_file_create(context, notebook_id, ".", "broken.md.vne", &suffix_id.value),
            VXCORE_OK);
  write_file(fixture.path + "/broken.md.vne", "not encrypted");
  EncryptionTestString status;
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook_id, "broken.md.vne", &status.value),
            VXCORE_ERR_ENCRYPTION_FORMAT);
  ASSERT_NULL(status.value);
  EncryptionTestString marker_id;
  ASSERT_EQ(vxcore_file_create(context, notebook_id, ".", "marker.md", &marker_id.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_update_metadata(context, notebook_id, "marker.md", "{\"encrypted\":true}"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook_id, "marker.md", &status.value),
            VXCORE_ERR_ENCRYPTION_FORMAT);
  ASSERT_NULL(status.value);
  for (const auto *path : {"broken.md.vne", "marker.md"}) {
    EncryptionTestString folder;
    ASSERT_EQ(vxcore_node_get_attachments_folder(context, notebook_id, path, &folder.value),
              VXCORE_OK);
    ASSERT_NOT_NULL(folder.value);
    EncryptionTestString attachments;
    ASSERT_EQ(vxcore_node_list_attachments(context, notebook_id, path, &attachments.value),
              VXCORE_OK);
    ASSERT(nlohmann::json::parse(attachments.value) == nlohmann::json::array());
  }
  return 0;
}

int test_buffer_hidden_encryption_magic_fails_closed() {
  for (const auto &prefix : {std::string("VNOTEE1\0", 8), std::string("VNEKEY1\0", 8)}) {
    EncryptionFixture fixture;
    ASSERT_EQ(fixture.error, VXCORE_OK);
    const auto context = fixture.context.value;
    const auto notebook_id = fixture.notebook_id.value;
    EncryptionTestString file_id;
    ASSERT_EQ(vxcore_file_create(context, notebook_id, ".", "disguised.md", &file_id.value),
              VXCORE_OK);
    const auto path = fixture.path + "/disguised.md";
    const auto ordinary = prefix.substr(0, 7) + "\nThis is ordinary text\n";
    write_file(path, ordinary);
    {
      EncryptionTestString buffer;
      ASSERT_EQ(vxcore_buffer_open(context, notebook_id, "disguised.md", &buffer.value), VXCORE_OK);
      const void *data = nullptr;
      size_t size = 0;
      ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
      ASSERT_EQ(std::string(static_cast<const char *>(data), size), ordinary);
      ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
      ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
    }
    const auto ciphertext = prefix + "not a plaintext document";
    write_file(path, ciphertext);
    EncryptionTestString buffer;
    ASSERT_EQ(vxcore_buffer_open(context, notebook_id, "disguised.md", &buffer.value), VXCORE_OK);
    const void *data = nullptr;
    size_t size = 0;
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size),
              VXCORE_ERR_ENCRYPTION_FORMAT);
    // Even a caller ignoring the read error cannot overwrite ciphertext as plaintext.
    const std::string replacement = "replacement text";
    vxcore_buffer_set_content_raw(context, buffer.value, replacement.data(), replacement.size());
    ASSERT_EQ(vxcore_buffer_save(context, buffer.value), VXCORE_ERR_ENCRYPTION_FORMAT);
    ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_ERR_ENCRYPTION_FORMAT);
    ASSERT_EQ(read_file_content(path), ciphertext);
    ASSERT_FALSE(path_exists(path + ".vswp"));
    ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
    ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
    ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  }
  return 0;
}

std::string encryption_sha256(const std::string &bytes) {
  unsigned char digest[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(digest, reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
  char encoded[crypto_hash_sha256_BYTES * 2 + 1];
  sodium_bin2hex(encoded, sizeof(encoded), digest, sizeof(digest));
  return encoded;
}

int assert_encrypted_body_roundtrip(EncryptionFixture &fixture, const char *file_id,
                                    const std::string &path, const std::string &body,
                                    const std::string &saved, const std::string &backup) {
  const auto context = fixture.context.value;
  const auto relative =
      std::filesystem::relative(utf8_to_fs_path(path), utf8_to_fs_path(fixture.path))
          .generic_u8string();
  // This helper exercises a known protected path, not global UUID discovery.
  // Prove the authoritative local identity without auditing unrelated folders.
  EncryptionTestString record;
  ASSERT_EQ(
      vxcore_node_get_config(context, fixture.notebook_id.value, relative.c_str(), &record.value),
      VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(record.value).at("id"), std::string(file_id));
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open(context, fixture.notebook_id.value, relative.c_str(), &buffer.value),
            VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, saved.data(), saved.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_reload(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), saved);
  const auto disk = read_file_content(path);
  ASSERT_EQ(disk.substr(0, 8), std::string("VNOTEE1\0", 8));
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, backup.data(), backup.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(path), disk);
  ASSERT(encrypted_header(disk).at("version") == 2);
  ASSERT(encrypted_header(read_file_content(path + ".vswp")).at("version") == 2);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, "discarded", 9), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_recover_backup(context, buffer.value), VXCORE_OK);
  ASSERT_FALSE(path_exists(path + ".vswp"));
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), backup);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, fixture.notebook_id.value, relative.c_str(),
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  EncryptionTestString reopened;
  EncryptionTestString reopened_record;
  ASSERT_EQ(vxcore_node_get_config(context, fixture.notebook_id.value, relative.c_str(),
                                   &reopened_record.value),
            VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(reopened_record.value).at("id"), std::string(file_id));
  ASSERT_EQ(
      vxcore_buffer_open(context, fixture.notebook_id.value, relative.c_str(), &reopened.value),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, reopened.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), backup);
  ASSERT_EQ(vxcore_buffer_close(context, reopened.value), VXCORE_OK);
  return 0;
}

int test_encryption_setup_ignores_unrelated_folder_corruption() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  EncryptionTestString folder, file;
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Unrelated", &folder.value), VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "source.md", &file.value), VXCORE_OK);
  const std::string body = "# protect only this note\r\n";
  write_file(fixture.path + "/source.md", body);
  const auto unrelated = fixture.path + "/vx_notebook/contents/Unrelated/vx.json";
  const std::string malformed = "{unrelated malformed folder metadata";
  write_file(unrelated, malformed);
  auto config = nlohmann::json::parse(read_file_content(fixture.config_path()));
  config.erase("encryptionInitialized");
  write_file(fixture.config_path(), config.dump());
  ASSERT(encryption_status(context, notebook).at("encryptionInitialized").is_null());
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString protected_path;
  const auto hash = encryption_sha256(body);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", body.data(), body.size(),
                                           hash.c_str(), &protected_path.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(protected_path.value), "source.md.vne");
  ASSERT_EQ(read_file_content(unrelated), malformed);
  // Global identity lookup must still fail closed when its authoritative
  // inventory is incomplete; explicit current-path crypto IO is independent.
  EncryptionTestString unresolved;
  ASSERT_NE(vxcore_buffer_open_by_node_id(context, file.value, &unresolved.value), VXCORE_OK);
  ASSERT_NULL(unresolved.value);
  ASSERT_EQ(assert_encrypted_body_roundtrip(fixture, file.value, fixture.path + "/source.md.vne",
                                            body, "saved protected body", "backup protected body"),
            0);
  ASSERT_EQ(read_file_content(unrelated), malformed);
  const auto encrypted_bytes = read_file_content(fixture.path + "/source.md.vne");
  const auto encrypted_hash = encryption_sha256(encrypted_bytes);
  EncryptionTestString plain_path;
  ASSERT_EQ(vxcore_encryption_unprotect_note(context, notebook, "source.md.vne", nullptr, 0,
                                             encrypted_hash.c_str(), &plain_path.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(plain_path.value), "source.md");
  ASSERT_EQ(read_file_content(fixture.path + "/source.md"), "backup protected body");
  ASSERT_EQ(read_file_content(unrelated), malformed);
  return 0;
}

int test_encryption_rejects_local_and_indexed_identity_collisions() {
  for (const bool foreign_folder : {false, true}) {
    EncryptionFixture fixture;
    ASSERT_EQ(fixture.error, VXCORE_OK);
    const auto context = fixture.context.value;
    const auto notebook = fixture.notebook_id.value;
    ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
    EncryptionTestString folder, source, other;
    ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Unrelated", &folder.value), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(context, notebook, "", "source.md", &source.value), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(context, notebook, foreign_folder ? "Unrelated" : "", "other.md",
                                 &other.value),
              VXCORE_OK);
    const std::string body = "keep source content";
    write_file(fixture.path + "/source.md", body);
    const auto parent_config = fixture.path + "/vx_notebook/contents/vx.json";
    auto config = nlohmann::json::parse(read_file_content(parent_config));
    for (auto &file : config["files"]) {
      if (file["name"] == "source.md") file["id"] = other.value;
    }
    write_file(parent_config, config.dump());
    write_file(fixture.path + "/vx_notebook/contents/Unrelated/vx.json", "{unrelated corruption");
    const auto before = encryption_file_tree(fixture.path);
    EncryptionTestString converted;
    const auto hash = encryption_sha256(body);
    ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", body.data(),
                                             body.size(), hash.c_str(), &converted.value),
              VXCORE_ERR_INVALID_STATE);
    ASSERT_NULL(converted.value);
    ASSERT(encryption_file_tree(fixture.path) == before);
    EncryptionTestString other_path;
    ASSERT_EQ(vxcore_node_get_path_by_id(context, notebook, other.value, &other_path.value),
              VXCORE_OK);
    ASSERT_EQ(std::string(other_path.value), foreign_folder ? "Unrelated/other.md" : "other.md");
  }
  return 0;
}

int test_encryption_missing_key_candidate_and_runtime_guards() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  EncryptionTestString file;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "orphan.txt", "text", "body", 4,
                                          &file.value),
            VXCORE_OK);
  ASSERT_EQ(make_legacy_note(fixture, fixture.path + "/orphan.txt.vne"), 0);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(fixture.key_path())));
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto before = encryption_file_tree(fixture.path);
  ASSERT(encryption_status(context, notebook).at("initialized") == false);
  EncryptionTestString status;
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "orphan.txt.vne", &status.value),
            VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED);
  ASSERT_NULL(status.value);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "orphan.txt.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED);
  ASSERT_NE(vxcore_encryption_migrate_note(context, notebook, "orphan.txt.vne"), VXCORE_OK);
  ASSERT(encryption_file_tree(fixture.path) == before);
  // Explicit creation of another context cannot repair or overwrite a lost legacy key.
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  ASSERT_FALSE(path_exists(fixture.key_path()));
  ASSERT_EQ(read_file_content(fixture.path + "/orphan.txt.vne"), before.at("orphan.txt.vne"));
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "orphan.txt.vne", &status.value),
            VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED);
  return 0;
}

struct EncryptionResourceCapture {
  int calls = 0;
  std::string bytes;
};

void capture_encryption_resource(const void *data, size_t size, void *userdata) {
  auto &capture = *static_cast<EncryptionResourceCapture *>(userdata);
  ++capture.calls;
  capture.bytes = size ? std::string(static_cast<const char *>(data), size) : std::string();
}

int test_self_contained_snapshot_schema() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  using Codec = vxcore::EncryptedNote;
  Codec::KeyEnvelope envelope;
  Codec::Key master, notebook_key, note_key;
  ASSERT_EQ(Codec::PrepareNewKeys(fixture.notebook_id.value, kEncryptionPassword.data(),
                                  kEncryptionPassword.size(), envelope, master, notebook_key),
            VXCORE_OK);
  ASSERT_EQ(Codec::GenerateKey(note_key), VXCORE_OK);
  std::string document;
  ASSERT_EQ(Codec::GenerateIdentity(document), VXCORE_OK);
  const std::vector<uint8_t> body = {'b', 'o', 'd', 'y', 0, 'x'};
  const nlohmann::json manifest = {{"editorType", "text"}};
  const auto path = utf8_to_fs_path(fixture.path) / "snapshot.vne";
  const std::set<std::string> fields = {"version",
                                        "kind",
                                        "documentId",
                                        "objectId",
                                        "notebookKeyId",
                                        "keyNonce",
                                        "wrappedNoteKey",
                                        "vaultId",
                                        "notebookId",
                                        "kdf",
                                        "opslimit",
                                        "memlimit",
                                        "salt",
                                        "masterNonce",
                                        "wrappedMasterKey",
                                        "notebookNonce",
                                        "wrappedNotebookKey"};
  for (const int revision : {-1, 37}) {
    Codec::ObjectHeader header;
    ASSERT_EQ(Codec::WriteNoteSnapshot(path, envelope, notebook_key, note_key, document, body,
                                       manifest, &header, nullptr, revision),
              VXCORE_OK);
    const auto bytes = read_file_content(fs_path_to_utf8(path));
    const auto json = encrypted_header(bytes);
    std::set<std::string> actual;
    for (auto it = json.begin(); it != json.end(); ++it) actual.insert(it.key());
    ASSERT(actual == fields);
    ASSERT(json.at("version") == 2);
    ASSERT(json.at("kind") == (revision < 0 ? "note" : "backup"));
    ASSERT(json.at("notebookId") == fixture.notebook_id.value);
    ASSERT(json.at("kdf") == "argon2id13");
    ASSERT(json.at("opslimit") == 3);
    ASSERT(json.at("memlimit") == 67108864);
    ASSERT_EQ(bytes.find("PRIVATE_PASSWORD_SENTINEL_7e9d"), std::string::npos);
    EncryptionSnapshotFixture independent;
    std::string payload;
    ASSERT_EQ(independent.load(fixture, bytes, payload), 0);
    const size_t offset = revision < 0 ? 0 : 4;
    if (revision >= 0)
      ASSERT_EQ(EncryptionSnapshotFixture::little32(payload, 0), uint32_t(revision));
    ASSERT_EQ(payload.substr(offset + 8, body.size()), std::string(body.begin(), body.end()));
    ASSERT(nlohmann::json::parse(payload.substr(offset + 12 + body.size())) == manifest);
    ASSERT_FALSE(path_exists(fixture.key_path()));
  }
  return 0;
}

int test_sync_reconfiguration_preserves_trusted_root_boundary() {
  EncryptionFixture fixture(true);
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  const auto root = utf8_to_fs_path(fixture.path);
  std::filesystem::create_directory(root / "vx_notebook/vx_sync");
  ASSERT_EQ(vxcore_sync_check_reconfiguration(context, notebook), VXCORE_OK);
  for (const auto *relative : {"", "vx_notebook", "vx_notebook/vx_sync"}) {
    const auto source = *relative ? root / relative : root;
    const auto target = fixture.directory.path() / "guard-target";
    std::filesystem::rename(source, target);
    const auto before = encryption_file_tree(fs_path_to_utf8(target));
    VxCoreError result = VXCORE_OK;
    std::map<std::string, std::string> after;
    {
      EncryptionTestDirectoryLink link;
      link.path = fs_path_to_utf8(source);
      const bool linked = vxcore_test::create_junction(fs_path_to_utf8(target), link.path);
      if (!linked) {
        link.path.clear();
        std::filesystem::rename(target, source);
        ASSERT_TRUE(linked);
      }
      result = vxcore_sync_check_reconfiguration(context, notebook);
      after = encryption_file_tree(fs_path_to_utf8(target));
    }
    std::filesystem::rename(target, source);
    ASSERT_EQ(result, VXCORE_ERR_INVALID_STATE);
    ASSERT(after == before);
    ASSERT_EQ(vxcore_sync_check_reconfiguration(context, notebook), VXCORE_OK);
  }
  return 0;
}

int test_legacy_note_and_backup_migration() {
  // Include a real backup under an aliased parent: both publications and a retry
  // must retain the same trusted notebook target.
  const std::pair<bool, bool> scenarios[] = {{false, false}, {false, true}, {true, true}};
  for (const auto &[aliased_parent, backup_present] : scenarios) {
    EncryptionFixture fixture(aliased_parent);
    ASSERT_EQ(fixture.error, VXCORE_OK);
    auto context = fixture.context.value;
    const auto notebook = fixture.notebook_id.value;
    ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
    const std::string original_body = "legacy persisted body\r\n";
    const std::string backup_body = "legacy unsaved backup\r\n";
    EncryptionTestString file;
    ASSERT_EQ(
        vxcore_encryption_create_note(context, notebook, "", "legacy.md", "markdown",
                                      original_body.data(), original_body.size(), &file.value),
        VXCORE_OK);
    const auto path = fixture.path + "/legacy.md.vne";
    ASSERT_EQ(make_legacy_note(fixture, path), 0);
    if (backup_present) {
      EncryptionSnapshotFixture legacy;
      std::string payload, backup;
      ASSERT_EQ(legacy.load(fixture, read_file_content(path), payload), 0);
      legacy.header["kind"] = "backup";
      legacy.header["objectId"] = EncryptionSnapshotFixture::identity();
      ASSERT_EQ(legacy.make_legacy_header(), 0);
      const auto manifest = nlohmann::json({{"editorType", "markdown"}}).dump();
      ASSERT_EQ(legacy.encode(backup_body, manifest, backup, 37), 0);
      write_file(path + ".vswp", backup);
    }
    const auto original = read_file_content(path);
    const auto original_backup = backup_present ? read_file_content(path + ".vswp") : std::string();
    const auto metadata_path = fixture.path + "/vx_notebook/contents/vx.json";
    const auto original_metadata = read_file_content(metadata_path);
    ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "legacy.md.vne"), VXCORE_OK);
    const auto migrated = read_file_content(path);
    const auto old_header = encrypted_header(original);
    const auto new_header = encrypted_header(migrated);
    ASSERT(new_header.at("version") == 2);
    for (const auto *field : {"documentId", "objectId", "notebookKeyId", "kind"}) {
      ASSERT(new_header.at(field) == old_header.at(field));
    }
    const auto payload_bytes = [](const std::string &bytes) {
      return bytes.substr(12 + EncryptionSnapshotFixture::little32(bytes, 8));
    };
    ASSERT_EQ(payload_bytes(migrated), payload_bytes(original));
    ASSERT_EQ(read_file_content(metadata_path), original_metadata);
    if (backup_present) {
      const auto migrated_backup = read_file_content(path + ".vswp");
      ASSERT(encrypted_header(migrated_backup).at("version") == 2);
      ASSERT_EQ(payload_bytes(migrated_backup), payload_bytes(original_backup));
      EncryptionSnapshotFixture decoded;
      std::string payload;
      ASSERT_EQ(decoded.load(fixture, migrated_backup, payload), 0);
      ASSERT_EQ(EncryptionSnapshotFixture::little32(payload, 0), uint32_t(37));
      ASSERT_EQ(payload.substr(12, backup_body.size()), backup_body);
      // A backup-first interruption is retryable without rewriting the already migrated backup.
      write_file(path, original);
      ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "legacy.md.vne"), VXCORE_OK);
      ASSERT_EQ(read_file_content(path + ".vswp"), migrated_backup);
    }
    const auto migrated_tree = encryption_file_tree(fixture.path);
    ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "legacy.md.vne"), VXCORE_OK);
    ASSERT(encryption_file_tree(fixture.path) == migrated_tree);
    ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(fixture.key_path())));
    vxcore_context_destroy(context);
    fixture.context.value = nullptr;
    ASSERT_EQ(vxcore_context_create(nullptr, &fixture.context.value), VXCORE_OK);
    context = fixture.context.value;
    EncryptionTestString reopened;
    ASSERT_EQ(vxcore_notebook_open(context, fixture.path.c_str(), &reopened.value), VXCORE_OK);
    ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "legacy.md.vne",
                                            kEncryptionPassword.data(), kEncryptionPassword.size()),
              VXCORE_OK);
    EncryptionTestString buffer;
    ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
    const void *data = nullptr;
    size_t size = 0;
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
    ASSERT_EQ(std::string(static_cast<const char *>(data), size), original_body);
    if (backup_present) {
      ASSERT_EQ(vxcore_buffer_recover_backup(context, buffer.value), VXCORE_OK);
      ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
      ASSERT_EQ(std::string(static_cast<const char *>(data), size), backup_body);
    }
    ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  }
  return 0;
}

int test_legacy_migration_rejects_unsafe_boundaries() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  EncryptionTestString file;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "legacy.txt", "text", "persisted",
                                          9, &file.value),
            VXCORE_OK);
  const auto path = fixture.path + "/legacy.txt.vne";
  ASSERT_EQ(make_legacy_note(fixture, path), 0);
  const auto original = read_file_content(path);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  auto before = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "legacy.txt.vne"),
            VXCORE_ERR_READ_ONLY);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);
  EncryptionSnapshotFixture backup_codec;
  std::string payload, valid_backup, wrong_editor;
  ASSERT_EQ(backup_codec.load(fixture, original, payload), 0);
  backup_codec.header["kind"] = "backup";
  backup_codec.header["objectId"] = EncryptionSnapshotFixture::identity();
  ASSERT_EQ(backup_codec.make_legacy_header(), 0);
  ASSERT_EQ(backup_codec.encode("unsaved", "{\"editorType\":\"text\"}", valid_backup, 37), 0);
  ASSERT_EQ(backup_codec.encode("unsaved", "{\"editorType\":\"markdown\"}", wrong_editor, 37), 0);
  auto tampered_backup = valid_backup;
  tampered_backup.back() ^= 1;
  for (const auto &backup : {std::string("corrupt recovery data must not be discarded"),
                             tampered_backup, wrong_editor}) {
    write_file(path + ".vswp", backup);
    before = encryption_file_tree(fixture.path);
    ASSERT_NE(vxcore_encryption_migrate_note(context, notebook, "legacy.txt.vne"), VXCORE_OK);
    ASSERT(encryption_file_tree(fixture.path) == before);
  }
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(path + ".vswp")));
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), "persisted");
  ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "legacy.txt.vne"),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(read_file_content(path), original);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  std::unique_ptr<vxcore::EncryptionKeySource> source;
  ASSERT_EQ(vxcore::EncryptionKeySource::Read(
                utf8_to_fs_path(path), utf8_to_fs_path(fixture.path + "/vx_notebook"), source),
            VXCORE_OK);
  auto replacement = encrypted_header(original);
  replacement["objectId"] = EncryptionSnapshotFixture::identity();
  write_file(path, replace_encrypted_header(original, replacement.dump()));
  ASSERT_NE(source->Revalidate(), VXCORE_OK);
  before = encryption_file_tree(fixture.path);
  ASSERT_NE(vxcore_encryption_migrate_note(context, notebook, "legacy.txt.vne"), VXCORE_OK);
  ASSERT(encryption_file_tree(fixture.path) == before);
  write_file(path, original);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  before = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_migrate_note(context, notebook, "legacy.txt.vne"),
            VXCORE_ERR_ENCRYPTION_LOCKED);
  ASSERT(encryption_file_tree(fixture.path) == before);
  return 0;
}

int test_protected_move_ignores_unrelated_broken_subfolder() {
  EncryptionFixture fixture(true);
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);

  // Create an unrelated subfolder and delete its vx.json to simulate a broken subfolder entry.
  EncryptionTestString broken_parent, missing_child, dest_folder, file;
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "BrokenParent", &broken_parent.value),
            VXCORE_OK);
  ASSERT_EQ(
      vxcore_folder_create(context, notebook, "BrokenParent", "MissingChild", &missing_child.value),
      VXCORE_OK);
  std::error_code ec;
  std::filesystem::remove(utf8_to_fs_path(fixture.path) / "vx_notebook" / "contents" /
                              "BrokenParent" / "MissingChild" / "vx.json",
                          ec);
  ASSERT_FALSE(ec);

  const std::string body = "# PROTECTED_MOVE_BODY\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "secret.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Moved", &dest_folder.value), VXCORE_OK);

  // Moving the protected note must succeed and must not trigger recovery-required state.
  ASSERT_EQ(vxcore_node_move(context, notebook, "secret.md.vne", "Moved"), VXCORE_OK);
  ASSERT_FALSE(path_exists(fixture.path + "/secret.md.vne"));
  ASSERT_TRUE(path_exists(fixture.path + "/Moved/secret.md.vne"));

  // Verify the moved note is still readable after unlocking (no recovery-required lockout).
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "Moved/secret.md.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  return 0;
}

int test_protected_move_rejects_destination_id_collision() {
  EncryptionFixture fixture(true);
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);

  EncryptionTestString file, dest_folder, other_file;
  const std::string body = "# PROTECTED_COLLISION_BODY\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "secret.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Moved", &dest_folder.value), VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook, "Moved", "other.md", &other_file.value),
            VXCORE_OK);

  // Inject a colliding ID on a differently named file in the destination folder's vx.json.
  const std::string dest_cfg_path = fixture.path + "/vx_notebook/contents/Moved/vx.json";
  auto dest_json = nlohmann::json::parse(read_file_content(dest_cfg_path));
  dest_json["files"][0]["id"] = std::string(file.value);
  const std::string injected = dest_json.dump(2);
  write_file(dest_cfg_path, injected);

  const std::string before_src = read_file_content(fixture.path + "/secret.md.vne");
  ASSERT_EQ(vxcore_node_move(context, notebook, "secret.md.vne", "Moved"),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_TRUE(path_exists(fixture.path + "/secret.md.vne"));
  ASSERT_FALSE(path_exists(fixture.path + "/Moved/secret.md.vne"));
  ASSERT_EQ(read_file_content(fixture.path + "/secret.md.vne"), before_src);
  ASSERT_EQ(read_file_content(dest_cfg_path), injected);
  return 0;
}

int test_protected_move_rejects_unrelated_sibling_id_collision() {
  EncryptionFixture fixture(true);
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);

  EncryptionTestString file, src_sibling, dest_folder, dest_sibling;
  const std::string body = "# PROTECTED_SIBLING_COLLISION_BODY\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "secret.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "src_sib.md", &src_sibling.value), VXCORE_OK);
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Moved", &dest_folder.value), VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook, "Moved", "dst_sib.md", &dest_sibling.value),
            VXCORE_OK);

  // Two OTHER records (not secret.md.vne) share an ID across source and destination.
  const std::string dest_cfg_path = fixture.path + "/vx_notebook/contents/Moved/vx.json";
  auto dest_json = nlohmann::json::parse(read_file_content(dest_cfg_path));
  dest_json["files"][0]["id"] = std::string(src_sibling.value);
  const std::string injected = dest_json.dump(2);
  write_file(dest_cfg_path, injected);

  ASSERT_EQ(vxcore_node_move(context, notebook, "secret.md.vne", "Moved"),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_TRUE(path_exists(fixture.path + "/secret.md.vne"));
  ASSERT_FALSE(path_exists(fixture.path + "/Moved/secret.md.vne"));
  // Must NOT have entered recovery-required lockout: unlocking the note still works.
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "secret.md.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  return 0;
}

int test_protected_move_missing_dest_ancestor_fails_cleanly() {
  EncryptionFixture fixture(true);
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);

  EncryptionTestString file, parent_a, child_b, extra_file;
  const std::string body = "# PROTECTED_MISSING_ANCESTOR_BODY\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "secret.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "AncParent", &parent_a.value), VXCORE_OK);
  ASSERT_EQ(vxcore_folder_create(context, notebook, "AncParent", "DestChild", &child_b.value),
            VXCORE_OK);

  // Remove AncParent/vx.json while leaving AncParent/DestChild/vx.json intact.
  std::error_code ec;
  std::filesystem::remove(
      utf8_to_fs_path(fixture.path) / "vx_notebook" / "contents" / "AncParent" / "vx.json", ec);
  ASSERT_FALSE(ec);

  // Move must fail pre-publication and MUST NOT leave the notebook in recovery-required lockout.
  ASSERT_EQ(vxcore_node_move(context, notebook, "secret.md.vne", "AncParent/DestChild"),
            VXCORE_ERR_NOT_FOUND);
  ASSERT_TRUE(path_exists(fixture.path + "/secret.md.vne"));
  ASSERT_FALSE(path_exists(fixture.path + "/AncParent/DestChild/secret.md.vne"));
  // Notebook remains writable (no recovery lockout).
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "still_writable.md", &extra_file.value),
            VXCORE_OK);
  return 0;
}

int test_encryption_note_through_aliased_parent() {
  EncryptionFixture fixture(true);
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  const std::string body = "# PRIVATE_ALIAS_BODY\r\n";
  EncryptionTestString file;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "alias.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_NOT_NULL(file.value);
  ASSERT_FALSE(path_exists(fixture.path + "/alias.md"));
  const auto alias_path = fixture.path + "/alias.md.vne";
  const auto ciphertext = read_file_content(alias_path);
  ASSERT_EQ(ciphertext.substr(0, 8), std::string("VNOTEE1\0", 8));
  ASSERT_EQ(ciphertext.find("PRIVATE_ALIAS_BODY"), std::string::npos);
  ASSERT_EQ(assert_encrypted_body_roundtrip(fixture, file.value, alias_path, body,
                                            "# alias saved\r\n", "# alias backup\r\n"),
            0);

  EncryptionTestString source, protected_path;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "source.md", &source.value), VXCORE_OK);
  const std::string original = "source body\r\n";
  const std::string protected_body = "protected source\r\n";
  const auto source_path = fixture.path + "/source.md";
  write_file(source_path, original);
  write_file(source_path + ".vswp", "source backup\r\n");
  const auto source_hash = encryption_sha256(original);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", protected_body.data(),
                                           protected_body.size(), source_hash.c_str(),
                                           &protected_path.value),
            VXCORE_OK);
  ASSERT_NOT_NULL(protected_path.value);
  ASSERT_EQ(std::string(protected_path.value), "source.md.vne");
  ASSERT_FALSE(path_exists(source_path));
  ASSERT_FALSE(path_exists(source_path + ".vswp"));
  const auto protected_absolute = source_path + ".vne";
  // The roundtrip checks the known path's authoritative record retains the original UUID.
  ASSERT_EQ(
      assert_encrypted_body_roundtrip(fixture, source.value, protected_absolute, protected_body,
                                      "protected saved\r\n", "protected backup\r\n"),
      0);

  EncryptionTestString folder;
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Moved", &folder.value), VXCORE_OK);
  ASSERT_EQ(vxcore_node_move(context, notebook, "alias.md.vne", "Moved"), VXCORE_OK);
  ASSERT_FALSE(path_exists(alias_path));
  const auto moved_path = fixture.path + "/Moved/alias.md.vne";
  const auto moved_ciphertext = read_file_content(moved_path);
  ASSERT_EQ(moved_ciphertext.substr(0, 8), std::string("VNOTEE1\0", 8));
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT_EQ(vxcore_node_delete(context, notebook, "Moved/alias.md.vne"), VXCORE_OK);
  ASSERT_FALSE(path_exists(moved_path));
  EncryptionTestString recycle;
  ASSERT_EQ(vxcore_notebook_get_recycle_bin_path(context, notebook, &recycle.value), VXCORE_OK);
  int recycled = 0;
  for (const auto &entry : std::filesystem::directory_iterator(utf8_to_fs_path(recycle.value))) {
    const auto recovered = entry.path() / "Moved" / "alias.md.vne";
    if (!std::filesystem::exists(recovered)) continue;
    ++recycled;
    ASSERT_EQ(read_file_content(fs_path_to_utf8(recovered)), moved_ciphertext);
    const auto metadata_path = entry.path() / "vx_notebook" / "contents" / "Moved" / "vx.json";
    const auto metadata = nlohmann::json::parse(read_file_content(fs_path_to_utf8(metadata_path)));
    ASSERT_EQ(metadata["files"][0]["id"], std::string(file.value));
  }
  ASSERT_EQ(recycled, 1);

  const auto live_ciphertext = read_file_content(protected_absolute);
  ASSERT_EQ(vxcore_notebook_close(context, notebook), VXCORE_OK);
  const auto residue = utf8_to_fs_path(fixture.path) / "vx_notebook" / "vx_transfer" /
                       "encryption" / "00000000-0000-4000-8000-000000000001";
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::create_directory(residue, ec));
  ASSERT_FALSE(ec);
  write_file(fs_path_to_utf8(residue / "orphan.vne"), live_ciphertext);
  ASSERT_EQ(read_file_content(fs_path_to_utf8(residue / "orphan.vne")), live_ciphertext);
  EncryptionTestString reopened;
  ASSERT_EQ(vxcore_notebook_open(context, fixture.path.c_str(), &reopened.value), VXCORE_OK);
  ASSERT_FALSE(std::filesystem::exists(residue));
  ASSERT_EQ(read_file_content(protected_absolute), live_ciphertext);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, reopened.value, "source.md.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  EncryptionTestString after_recovery;
  const std::string recovered_body = "after recovery\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, reopened.value, "", "after-recovery.md",
                                          "markdown", recovered_body.data(), recovered_body.size(),
                                          &after_recovery.value),
            VXCORE_OK);
  ASSERT_NOT_NULL(after_recovery.value);
  return 0;
}

int test_encryption_rejects_links_within_notebook() {
  enum class LinkedAncestor { Content, Metadata, Staging };
  for (const auto ancestor :
       {LinkedAncestor::Content, LinkedAncestor::Metadata, LinkedAncestor::Staging}) {
    EncryptionFixture fixture;
    ASSERT_EQ(fixture.error, VXCORE_OK);
    const auto context = fixture.context.value;
    const auto notebook = fixture.notebook_id.value;
    ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
    const auto root = utf8_to_fs_path(fixture.path);
    const auto target = fixture.directory.path() / "link-target";
    const auto staging = root / "vx_notebook" / "vx_transfer" / "encryption";
    auto config = root / "vx_notebook" / "contents" / "vx.json";
    std::filesystem::path link;
    const char *parent = "";
    std::error_code ec;
    if (ancestor == LinkedAncestor::Content) {
      EncryptionTestString folder;
      ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Linked", &folder.value), VXCORE_OK);
      parent = "Linked";
      config = config.parent_path() / "Linked" / "vx.json";
      link = root / "Linked";
      std::filesystem::rename(link, target, ec);
    } else if (ancestor == LinkedAncestor::Metadata) {
      // Move only folder configs, never the metadata directory of an open notebook.
      link = root / "vx_notebook" / "contents";
      std::filesystem::rename(link, target, ec);
      config = target / "vx.json";
    } else {
      ASSERT_TRUE(std::filesystem::create_directory(target, ec));
      ASSERT_FALSE(ec);
      std::filesystem::create_directories(staging.parent_path(), ec);
      link = staging;
    }
    ASSERT_FALSE(ec);
    const auto link_utf8 = fs_path_to_utf8(link);
    ASSERT_TRUE(vxcore_test::create_junction(fs_path_to_utf8(target), link_utf8));
    fixture.link.path = link_utf8;
    // Snapshot the physical target, not a tree containing the installed link.
    const auto before = encryption_file_tree(fs_path_to_utf8(target));
    const auto config_bytes = read_file_content(fs_path_to_utf8(config));
    EncryptionTestString rejected;
    const auto error = vxcore_encryption_create_note(context, notebook, parent, "blocked.md",
                                                     "markdown", "", 0, &rejected.value);
    ASSERT_EQ(error, VXCORE_ERR_INVALID_PARAM);
    ASSERT_NULL(rejected.value);
    ASSERT(encryption_file_tree(fs_path_to_utf8(target)) == before);
    ASSERT_EQ(read_file_content(fs_path_to_utf8(config)), config_bytes);
    ASSERT_FALSE(std::filesystem::exists(root / parent / "blocked.md"));
    ASSERT_FALSE(std::filesystem::exists(root / parent / "blocked.md.vne"));
    if (ancestor == LinkedAncestor::Staging) {
      ASSERT_TRUE(std::filesystem::is_empty(target));
    } else {
      ASSERT_FALSE(std::filesystem::exists(staging));
    }
  }

  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  ASSERT_EQ(initialize_test_encryption(context, fixture.notebook_id.value), VXCORE_OK);
  EncryptionTestString note;
  ASSERT_EQ(vxcore_encryption_create_note(context, fixture.notebook_id.value, "", "private.txt",
                                          "text", "body", 4, &note.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(context, fixture.notebook_id.value), VXCORE_OK);
  const auto link = fs_path_to_utf8(fixture.directory.path() / "root-link");
  ASSERT_TRUE(vxcore_test::create_junction(fixture.path, link));
  fixture.link.path = link;
  const auto before = encryption_file_tree(fixture.path);
  const auto config_path = fixture.path + "/vx_notebook/contents/vx.json";
  const auto config_bytes = read_file_content(config_path);
  EncryptionTestString reopened;
  const auto open_error = vxcore_notebook_open(context, link.c_str(), &reopened.value);
  if (open_error == VXCORE_OK) {
    ASSERT_EQ(vxcore_encryption_unlock_note(context, reopened.value, "private.txt.vne",
                                            kEncryptionPassword.data(), kEncryptionPassword.size()),
              VXCORE_ERR_INVALID_STATE);
  } else {
    // Recovery may reject the unsafe root before any key source is consulted.
    ASSERT_EQ(open_error, VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED);
    ASSERT_NULL(reopened.value);
  }
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(read_file_content(config_path), config_bytes);
  ASSERT_FALSE(path_exists(fixture.path + "/blocked.md"));
  ASSERT_FALSE(path_exists(fixture.path + "/blocked.md.vne"));
  return 0;
}

int test_encryption_create_note_transaction() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  const std::string unrelated_vault = "unrelated corrupt legacy vault";
  write_file(fixture.key_path(), unrelated_vault);
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  struct BodyCase {
    const char *name;
    const char *editor;
    std::string body;
    std::string saved;
    std::string backup;
  };
  const BodyCase cases[] = {
      {"created.md", "markdown", "\xEF\xBB\xBF# PRIVATE_CREATED_BODY_7e9d\r\n",
       "# saved\r\n![image](vx_assets/original/image.png)\n",
       "\xEF\xBB\xBF# recovered\r\n[comment](comments.json)\n"},
      {"created.txt", "text", "", std::string("text\0with NUL\r\n", 15),
       std::string("\xEF\xBB\xBFtext\r\n\0tail", 15)},
      {"created.emind", "mindmap", "{\r\n \"root\": {\"text\": \"map\"}\r\n}\n",
       "{ \"root\": {\"text\": \"saved\"}, \"unknown\": [1,2] }\r\n",
       "\xEF\xBB\xBF{\r\n \"root\": {\"text\": \"recovered\"} }\n"}};
  for (const auto &item : cases) {
    EncryptionTestString file;
    ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", item.name, item.editor,
                                            item.body.data(), item.body.size(), &file.value),
              VXCORE_OK);
    ASSERT_NOT_NULL(file.value);
    ASSERT_FALSE(path_exists(fixture.path + "/" + item.name));
    const auto path = fixture.path + "/" + item.name + ".vne";
    ASSERT_EQ(read_file_content(path).find("PRIVATE_CREATED_BODY_7e9d"), std::string::npos);
    ASSERT(encrypted_header(read_file_content(path)).at("version") == 2);
    ASSERT_EQ(assert_encrypted_body_roundtrip(fixture, file.value, path, item.body, item.saved,
                                              item.backup),
              0);
  }
  const auto before = encryption_file_tree(fixture.path);
  EncryptionTestString duplicate;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "created.md", "markdown", "", 0,
                                          &duplicate.value),
            VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_NULL(duplicate.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "readonly.txt", "text", "", 0,
                                          &duplicate.value),
            VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(duplicate.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "empty.txt", "text", "", 0,
                                          &duplicate.value),
            VXCORE_OK);
  EncryptionTestString empty;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, duplicate.value, &empty.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, empty.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(size, static_cast<size_t>(0));
  ASSERT_EQ(vxcore_buffer_close(context, empty.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.key_path()), unrelated_vault);
  return 0;
}

int test_encryption_with_empty_sync_directory() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  const auto git_path = utf8_to_fs_path(fixture.path) / "vx_notebook" / "vx_sync";
  ASSERT_TRUE(std::filesystem::create_directory(git_path));

  EncryptionTestString status;
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, nullptr, &status.value), VXCORE_OK);
  ASSERT(nlohmann::json::parse(status.value) == expected_encryption_status(false, false));
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);

  EncryptionTestString file, converted;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "source.md", &file.value), VXCORE_OK);
  const std::string body = "PRIVATE_EMPTY_SYNC_BODY_7e9d\r\n";
  const auto source = fixture.path + "/source.md";
  write_file(source, body);
  const auto hash = encryption_sha256(body);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", body.data(), body.size(),
                                           hash.c_str(), &converted.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(converted.value), "source.md.vne");
  ASSERT_FALSE(path_exists(source));
  const auto encrypted_path = fixture.path + "/" + converted.value;
  ASSERT_EQ(assert_encrypted_body_roundtrip(fixture, file.value, encrypted_path, body,
                                            body + "saved", body + "recovered"),
            0);
  ASSERT_EQ(read_file_content(encrypted_path).find(body), std::string::npos);
  ASSERT_TRUE(std::filesystem::is_empty(git_path));
  return 0;
}

int test_webdav_encryption_state_survives_unregister_and_restart() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  EncryptionTestString file, buffer;
  const std::string body = "private WebDAV body";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "private.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(make_legacy_note(fixture, fixture.path + "/private.md.vne"), 0);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  const auto webdav = fixture.path + "/vx_notebook/vx_sync/webdav";
  std::filesystem::create_directories(utf8_to_fs_path(webdav));
  nlohmann::json state = {{"version", 1},
                          {"notebookId", notebook},
                          {"remoteUrl", "https://example.invalid/notebook/"},
                          {"usernameHash", encryption_sha256("user")},
                          {"entries", nlohmann::json::object()},
                          {"conflicts", nlohmann::json::object()}};
  write_file(webdav + "/state.json", state.dump());
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  // A clean retained Git repository and WebDAV private state may coexist.
  EncryptionTestGitRepository repository;
  git_repository_init_options options = GIT_REPOSITORY_INIT_OPTIONS_INIT;
  options.flags = GIT_REPOSITORY_INIT_MKPATH;
  options.workdir_path = fixture.path.c_str();
  ASSERT_EQ(git_repository_init_ext(&repository.value,
                                    (fixture.path + "/vx_notebook/vx_sync").c_str(), &options),
            0);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  const std::string operation = "00000000-0000-4000-8000-000000000001";
  const std::string snapshot = "snapshots/" + operation + "/00000000-0000-4000-8000-000000000002";
  std::filesystem::create_directories(utf8_to_fs_path(webdav + "/snapshots/" + operation));
  const auto key = read_file_content(fixture.key_path());
  write_file(webdav + "/" + snapshot, key);
  state["conflicts"]["vx_notebook/encryption.vne"] = {{"localSha256", encryption_sha256(key)},
                                                      {"remoteSha256", encryption_sha256(key)},
                                                      {"remoteEtag", "\"key\""},
                                                      {"localSnapshot", snapshot},
                                                      {"remoteSnapshot", snapshot},
                                                      {"isBinary", true},
                                                      {"canKeepBoth", false},
                                                      {"localModifiedUtc", 0},
                                                      {"remoteModifiedUtc", 0}};
  write_file(webdav + "/state.json", state.dump());
  ASSERT_EQ(vxcore_sync_unregister_notebook(context, notebook), VXCORE_OK);
  data = reinterpret_cast<const void *>(1);
  size = 1;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size),
            VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_NULL(data);
  ASSERT_EQ(size, size_t(0));
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, "rejected", 8),
            VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_EQ(vxcore_buffer_save(context, buffer.value), VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_ERR_SYNC_CONFLICT);
  EncryptionTestString rejected;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "rejected.md", "markdown", "", 0,
                                          &rejected.value),
            VXCORE_OK);
  ASSERT_NOT_NULL(rejected.value);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  vxcore_context_destroy(context);
  fixture.context.value = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &fixture.context.value), VXCORE_OK);
  context = fixture.context.value;
  ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook, kEncryptionPassword.data(),
                                              kEncryptionPassword.size()),
            VXCORE_ERR_SYNC_CONFLICT);
  EncryptionTestString status;
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "private.md.vne", &status.value),
            VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_NULL(status.value);
  // Selecting a revision does not retire the conflict before its applying sync commits.
  state["conflicts"]["vx_notebook/encryption.vne"]["resolution"] = "keep_remote";
  write_file(webdav + "/state.json", state.dump());
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "private.md.vne", &status.value),
            VXCORE_ERR_SYNC_CONFLICT);
  state["conflicts"] = nlohmann::json::object();
  write_file(webdav + "/state.json", state.dump());
  auto pending = state;
  pending.erase("entries");
  pending.erase("conflicts");
  pending["operationId"] = operation;
  pending["operations"] = nlohmann::json::array({{{"path", "vx_notebook/encryption.vne"},
                                                  {"kind", "file"},
                                                  {"action", "upsertLocal"},
                                                  {"expectedLocalKind", "file"},
                                                  {"expectedRemoteKind", "file"},
                                                  {"expectedLocalSha256", encryption_sha256(key)},
                                                  {"expectedRemoteEtag", "\"key\""},
                                                  {"oldSha256", nullptr},
                                                  {"newSha256", encryption_sha256(key)},
                                                  {"sourceSnapshot", snapshot},
                                                  {"previousSnapshot", nullptr},
                                                  {"scratchUrl", nullptr},
                                                  {"stage", "remoteConfirmed"}}});
  write_file(webdav + "/pending.json", pending.dump());
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "private.md.vne", &status.value),
            VXCORE_ERR_SYNC_CONFLICT);
  write_file(webdav + "/pending.json", "{unreadable");
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "private.md.vne", &status.value),
            VXCORE_ERR_ENCRYPTION_SYNC_STATE);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(webdav + "/pending.json")));
  ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook, kEncryptionPassword.data(),
                                              kEncryptionPassword.size()),
            VXCORE_OK);
  EncryptionTestString reopened;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &reopened.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, reopened.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  ASSERT_EQ(read_file_content(fixture.key_path()), key);
  return 0;
}

int test_encryption_sync_state_error_is_distinct() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  const auto stray = utf8_to_fs_path(fixture.path) / "vx_notebook" / "vx_sync" / "stray.txt";
  ASSERT_TRUE(std::filesystem::create_directory(stray.parent_path()));
  write_file(fs_path_to_utf8(stray), "preserve this leftover");
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto before = encryption_file_tree(fixture.path);
  EncryptionTestString status;
  ASSERT_EQ(vxcore_encryption_get_status(context, "missing-notebook", nullptr, &status.value),
            VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(status.value);
  ASSERT_EQ(vxcore_encryption_unlock_notebook(context, notebook, kEncryptionPassword.data(),
                                              kEncryptionPassword.size()),
            VXCORE_ERR_ENCRYPTION_SYNC_STATE);
  ASSERT(encryption_status(context, notebook).at("initialized") == false);
  ASSERT(encryption_file_tree(fixture.path) == before);
  return 0;
}

int test_key_conflict_blocks_cached_protected_body() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  EncryptionTestString file, buffer, ordinary;
  const std::string body = "protected cached body";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "private.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(make_legacy_note(fixture, fixture.path + "/private.md.vne"), 0);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  EncryptionTestGitRepository repository;
  git_repository_init_options options = GIT_REPOSITORY_INIT_OPTIONS_INIT;
  options.flags = GIT_REPOSITORY_INIT_MKPATH;
  options.workdir_path = fixture.path.c_str();
  const auto git_path = fixture.path + "/vx_notebook/vx_sync";
  ASSERT_EQ(git_repository_init_ext(&repository.value, git_path.c_str(), &options), 0);
  const auto key = read_file_content(fixture.key_path());
  git_oid oid;
  ASSERT_EQ(git_blob_create_frombuffer(&oid, repository.value, key.data(), key.size()), 0);
  git_index *raw_index = nullptr;
  ASSERT_EQ(git_repository_index(&raw_index, repository.value), 0);
  std::unique_ptr<git_index, decltype(&git_index_free)> index(raw_index, git_index_free);
  git_index_entry entry{};
  entry.mode = GIT_FILEMODE_BLOB;
  entry.id = oid;
  entry.path = "vx_notebook/encryption.vne";
  ASSERT_EQ(git_index_conflict_add(index.get(), &entry, &entry, &entry), 0);
  ASSERT_EQ(git_index_write(index.get()), 0);
  const void *data = reinterpret_cast<const void *>(1);
  size_t size = 1;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size),
            VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_NULL(data);
  ASSERT_EQ(size, size_t(0));
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, "rejected", 8),
            VXCORE_ERR_SYNC_CONFLICT);
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "ordinary.md", &ordinary.value), VXCORE_OK);
  EncryptionTestString plain;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, ordinary.value, &plain.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, plain.value, "ordinary", 8), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context, plain.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.path + "/ordinary.md"), "ordinary");
  ASSERT_EQ(git_index_conflict_cleanup(index.get()), 0);
  ASSERT_EQ(git_index_write(index.get()), 0);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  // A corrupt index or incomplete repository must not be mistaken for no sync.
  const std::string index_path = git_index_path(index.get());
  write_file(index_path, "invalid git index");
  ASSERT_EQ(read_file_content(index_path), "invalid git index");
  data = reinterpret_cast<const void *>(1);
  size = 1;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size),
            VXCORE_ERR_ENCRYPTION_SYNC_STATE);
  ASSERT_NULL(data);
  ASSERT_EQ(size, size_t(0));
  ASSERT_TRUE(
      std::filesystem::remove(utf8_to_fs_path(git_repository_path(repository.value)) / "HEAD"));
  EncryptionTestString status;
  ASSERT_EQ(vxcore_encryption_get_status(context, notebook, "private.md.vne", &status.value),
            VXCORE_ERR_ENCRYPTION_SYNC_STATE);
  ASSERT_NULL(status.value);
  data = reinterpret_cast<const void *>(1);
  size = 1;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size),
            VXCORE_ERR_ENCRYPTION_SYNC_STATE);
  ASSERT_NULL(data);
  ASSERT_EQ(size, size_t(0));
  return 0;
}

int test_encryption_protect_body_only() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString file;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "source.md", &file.value), VXCORE_OK);
  const std::string body =
      "\xEF\xBB\xBF# PRIVATE_CONVERTED_BODY_7e9d\r\n\r\nOriginal #privateTag\r\n";
  const auto source_path = fixture.path + "/source.md";
  write_file(source_path, body);
  EncryptionTestString before_tags;
  ASSERT_EQ(vxcore_tag_count_files_by_tag(context, notebook, &before_tags.value), VXCORE_OK);
  ASSERT(std::string(before_tags.value).find("privateTag") != std::string::npos);
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open(context, notebook, "source.md", &buffer.value), VXCORE_OK);
  const auto imported_source = fs_path_to_utf8(fixture.directory.path() / "salary-private.txt");
  const std::string attachment = "PRIVATE_CONVERTED_ATTACHMENT_7e9d";
  write_file(imported_source, attachment);
  EncryptionTestString attachment_name;
  ASSERT_EQ(vxcore_buffer_insert_attachment(context, buffer.value, imported_source.c_str(),
                                            &attachment_name.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(attachment_name.value), "salary-private.txt");
  EncryptionTestString assets;
  ASSERT_EQ(vxcore_node_get_attachments_folder(context, notebook, "source.md", &assets.value),
            VXCORE_OK);
  const std::string owned = std::string(assets.value) + "/salary-private.txt";
  const std::string image = std::string(assets.value) + "/original image.png";
  const std::string comments = std::string(assets.value) + "/comments.json";
  const std::string image_body("\x89PNG\r\n\x1a\n\0image", 14);
  const std::string comment_body =
      "{\"version\":1,\"comments\":[{\"text\":\"PRIVATE_COMMENT_7e9d\"}]}\r\n";
  write_file(image, image_body);
  write_file(comments, comment_body);
  ASSERT_EQ(vxcore_node_update_metadata(context, notebook, "source.md",
                                        "{\"custom\":\"unchanged\",\"commentCount\":1}"),
            VXCORE_OK);
  EncryptionTestString metadata_before, attachments_before;
  ASSERT_EQ(vxcore_node_get_metadata(context, notebook, "source.md", &metadata_before.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_list_attachments(context, notebook, "source.md", &attachments_before.value),
            VXCORE_OK);
  const auto assets_before = encryption_file_tree(assets.value);
  const std::string asset_prefix = "vx_assets/" + std::string(file.value) + "/";
  const std::string dirty = body + "![image](" + asset_prefix + "original%20image.png)\r\n" +
                            "[attachment](" + asset_prefix +
                            "salary-private.txt)\n<!-- comment:kept -->\r\n";
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, dirty.data(), dirty.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_OK);
  const auto source_hash = encryption_sha256(body);
  const auto dirty_hash = encryption_sha256(dirty);
  const auto before = encryption_file_tree(fixture.path);
  EncryptionTestString output;
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), nullptr, &output.value),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_NULL(output.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), "not-a-sha256", &output.value),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_NULL(output.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  // Hash the original file bytes, not the dirty body or normalized buffer text.
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), dirty_hash.c_str(), &output.value),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_NULL(output.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  write_file(source_path, body + "external writer\r\n");
  const auto externally_changed = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), source_hash.c_str(), &output.value),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_NULL(output.value);
  ASSERT(encryption_file_tree(fixture.path) == externally_changed);
  write_file(source_path, body);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), source_hash.c_str(), &output.value),
            VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(output.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), source_hash.c_str(), &output.value),
            VXCORE_ERR_ENCRYPTION_LOCKED);
  ASSERT_NULL(output.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  // No note exists for this ephemeral context yet; explicitly create a fresh one.
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", dirty.data(),
                                           dirty.size(), source_hash.c_str(), &output.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(output.value), "source.md.vne");
  EncryptionTestString after_tags;
  ASSERT_EQ(vxcore_tag_count_files_by_tag(context, notebook, &after_tags.value), VXCORE_OK);
  ASSERT(std::string(after_tags.value).find("privateTag") == std::string::npos);
  ASSERT_FALSE(path_exists(source_path));
  ASSERT_FALSE(path_exists(source_path + ".vswp"));
  ASSERT_EQ(read_file_content(owned), attachment);
  ASSERT_EQ(read_file_content(image), image_body);
  ASSERT_EQ(read_file_content(comments), comment_body);
  ASSERT(encryption_file_tree(assets.value) == assets_before);
  EncryptionTestString metadata_after, attachments_after, assets_after;
  ASSERT_EQ(vxcore_node_get_metadata(context, notebook, output.value, &metadata_after.value),
            VXCORE_OK);
  auto expected_metadata = nlohmann::json::parse(metadata_before.value);
  auto actual_metadata = nlohmann::json::parse(metadata_after.value);
  expected_metadata["encrypted"] = true;
  expected_metadata["editorType"] = "markdown";
  ASSERT(actual_metadata == expected_metadata);
  ASSERT_EQ(vxcore_node_list_attachments(context, notebook, output.value, &attachments_after.value),
            VXCORE_OK);
  ASSERT(nlohmann::json::parse(attachments_after.value) ==
         nlohmann::json::parse(attachments_before.value));
  ASSERT_EQ(
      vxcore_node_get_attachments_folder(context, notebook, output.value, &assets_after.value),
      VXCORE_OK);
  ASSERT_EQ(std::string(assets_after.value), std::string(assets.value));
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(assert_encrypted_body_roundtrip(fixture, file.value, fixture.path + "/" + output.value,
                                            dirty, dirty + "Saved\r\n", dirty + "Recovered\r\n"),
            0);
  ASSERT(encryption_file_tree(assets.value) == assets_before);
  for (const auto &entry : encryption_file_tree(fixture.path)) {
    ASSERT_EQ(entry.second.find("PRIVATE_CONVERTED_BODY_7e9d"), std::string::npos);
  }
  return 0;
}

int test_encryption_protect_configured_editors() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString configured;
  ASSERT_EQ(vxcore_filetype_list(context, &configured.value), VXCORE_OK);
  const auto original_types = nlohmann::json::parse(configured.value);
  auto types = original_types;
  for (auto &type : types) {
    if (type["name"] == "MindMap") type["suffixes"].push_back("custom-map");
    if (type["name"] == "Markdown") type["suffixes"] = nlohmann::json::array({"markdown"});
    if (type["name"] == "PDF") type["suffixes"].push_back("md");
  }
  ASSERT_EQ(vxcore_filetype_set(context, types.dump().c_str()), VXCORE_OK);
  const std::pair<const char *, std::string> cases[] = {
      {"source.txt", std::string("\xEF\xBB\xBFtext\r\n\0tail", 15)},
      {"source.custom-map", "{\r\n \"root\": {\"text\": \"original\"}, \"extra\": true\r\n}\n"}};
  for (const auto &item : cases) {
    EncryptionTestString file, output;
    ASSERT_EQ(vxcore_file_create(context, notebook, "", item.first, &file.value), VXCORE_OK);
    write_file(fixture.path + "/" + item.first, item.second);
    const auto hash = encryption_sha256(item.second);
    ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, item.first, item.second.data(),
                                             item.second.size(), hash.c_str(), &output.value),
              VXCORE_OK);
    ASSERT_EQ(std::string(output.value), std::string(item.first) + ".vne");
    ASSERT_FALSE(path_exists(fixture.path + "/" + item.first));
    ASSERT_EQ(
        assert_encrypted_body_roundtrip(fixture, file.value, fixture.path + "/" + output.value,
                                        item.second, item.second + "\r\n", item.second + "\n\n"),
        0);
  }
  EncryptionTestString unsupported, rejected;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "configured-pdf.md", &unsupported.value),
            VXCORE_OK);
  const std::string markdown = "# A suffix alone does not make this a Markdown note\n";
  write_file(fixture.path + "/configured-pdf.md", markdown);
  const auto hash = encryption_sha256(markdown);
  const auto before = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "configured-pdf.md", markdown.data(),
                                           markdown.size(), hash.c_str(), &rejected.value),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(rejected.value);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "also-pdf.md", "markdown",
                                          markdown.data(), markdown.size(), &rejected.value),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(rejected.value);
  ASSERT(encryption_file_tree(fixture.path) == before);
  ASSERT_EQ(vxcore_filetype_set(context, original_types.dump().c_str()), VXCORE_OK);
  return 0;
}

// Ordinary reopening must not acquire a protected key or retain the old provider.
int assert_unprotected_note_writable(EncryptionFixture &fixture, const char *file_id,
                                     const std::string &path, const std::string &body) {
  const auto context = fixture.context.value;
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  EncryptionTestString resolved, config, buffer;
  ASSERT_EQ(
      vxcore_node_get_path_by_id(context, fixture.notebook_id.value, file_id, &resolved.value),
      VXCORE_OK);
  ASSERT_EQ(std::string(resolved.value), path);
  ASSERT_EQ(vxcore_node_get_config(context, fixture.notebook_id.value, path.c_str(), &config.value),
            VXCORE_OK);
  const auto record = nlohmann::json::parse(config.value);
  ASSERT_EQ(record["id"], file_id);
  ASSERT_FALSE(record["metadata"].contains("encrypted"));
  ASSERT_FALSE(record["metadata"].contains("editorType"));
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file_id, &buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(size ? std::string(static_cast<const char *>(data), size) : std::string(), body);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  const auto saved = body + "\r\nordinary save without keys\r\n";
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, saved.data(), saved.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.path + "/" + path), saved);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  return 0;
}

int test_encryption_unprotect_body_only() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  write_file(fixture.key_path(), "unrelated corrupt legacy vault");
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString first, file, last, ordinary;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "before.md", &first.value), VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "source.md", &file.value), VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "after.md", &last.value), VXCORE_OK);
  const std::string persisted = "# persisted protected body\r\n";
  const auto source = fixture.path + "/source.md";
  write_file(source, persisted);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &ordinary.value), VXCORE_OK);
  const auto imported = fs_path_to_utf8(fixture.directory.path() / "attachment.bin");
  const std::string attachment("attachment\0bytes\r\n", 18);
  write_file(imported, attachment);
  EncryptionTestString attachment_name, assets;
  ASSERT_EQ(vxcore_buffer_insert_attachment(context, ordinary.value, imported.c_str(),
                                            &attachment_name.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_get_attachments_folder(context, notebook, "source.md", &assets.value),
            VXCORE_OK);
  write_file(std::string(assets.value) + "/image.png", std::string("\x89PNG\r\n\x1a\n\0image", 14));
  write_file(std::string(assets.value) + "/comments.json",
             "{\"version\":1,\"comments\":[{\"text\":\"keep comment\"}]}\r\n");
  ASSERT_EQ(
      vxcore_node_update_metadata(context, notebook, "source.md",
                                  "{\"custom\":{\"nested\":[1,true,\"kept\"]},\"commentCount\":1}"),
      VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(context, notebook, "kept"), VXCORE_OK);
  ASSERT_EQ(vxcore_tag_create(context, notebook, "second"), VXCORE_OK);
  ASSERT_EQ(vxcore_file_update_tags(context, notebook, "source.md", "[\"kept\",\"second\"]"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_update_timestamps(context, notebook, "source.md", 1234567, 2345678),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(context, ordinary.value), VXCORE_OK);
  EncryptionTestString protected_path;
  const auto original_hash = encryption_sha256(persisted);
  ASSERT_EQ(vxcore_encryption_protect_note(context, notebook, "source.md", persisted.data(),
                                           persisted.size(), original_hash.c_str(),
                                           &protected_path.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(protected_path.value), "source.md.vne");
  EncryptionTestString protected_buffer;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &protected_buffer.value), VXCORE_OK);
  const void *loaded = nullptr;
  size_t loaded_size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, protected_buffer.value, &loaded, &loaded_size),
            VXCORE_OK);
  const auto prefix = "vx_assets/" + std::string(file.value) + "/";
  const std::string dirty =
      "\xEF\xBB\xBF# current dirty writer\r\n![separate](" + prefix +
      "image.png)\r\n[attachment](" + prefix +
      "attachment.bin)\r\n![embedded][inline]\r\n"
      "[inline]: data:image/png;base64,iVBORw0KGgo=\r\n<!-- comment:kept -->\r\n";
  ASSERT_EQ(
      vxcore_buffer_set_content_raw(context, protected_buffer.value, dirty.data(), dirty.size()),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(context, protected_buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(source + ".vne.vswp").substr(0, 8), std::string("VNOTEE1\0", 8));
  const auto assets_before = encryption_file_tree(assets.value);
  const auto config_path = fixture.path + "/vx_notebook/contents/vx.json";
  const auto before = nlohmann::json::parse(read_file_content(config_path));
  EncryptionTestString attachments_before;
  ASSERT_EQ(
      vxcore_node_list_attachments(context, notebook, "source.md.vne", &attachments_before.value),
      VXCORE_OK);
  const auto hash = encryption_sha256(read_file_content(source + ".vne"));
  EncryptionTestString output;
  ASSERT_EQ(vxcore_encryption_unprotect_note(context, notebook, "source.md.vne", dirty.data(),
                                             dirty.size(), hash.c_str(), &output.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(output.value), "source.md");
  ASSERT_EQ(read_file_content(source), dirty);
  ASSERT_FALSE(path_exists(source + ".vne"));
  ASSERT_FALSE(path_exists(source + ".vne.vswp"));
  ASSERT_FALSE(path_exists(source + ".vswp"));
  ASSERT(encryption_file_tree(assets.value) == assets_before);
  const auto after = nlohmann::json::parse(read_file_content(config_path));
  auto expected_record = before["files"][1];
  ASSERT_EQ(expected_record["id"], file.value);
  ASSERT_EQ(expected_record["createdUtc"], 1234567);
  expected_record["name"] = "source.md";
  expected_record["metadata"].erase("encrypted");
  expected_record["metadata"].erase("editorType");
  ASSERT(after["files"][1]["modifiedUtc"] >= expected_record["modifiedUtc"]);
  expected_record["modifiedUtc"] = after["files"][1]["modifiedUtc"];
  ASSERT(after["files"][1] == expected_record);
  ASSERT(after["files"][0] == before["files"][0]);
  ASSERT(after["files"][2] == before["files"][2]);
  ASSERT_EQ(after["files"].size(), size_t(3));
  ASSERT(after["modifiedUtc"] >= before["modifiedUtc"]);
  EncryptionTestString attachments_after, assets_after, tagged;
  ASSERT_EQ(vxcore_node_list_attachments(context, notebook, output.value, &attachments_after.value),
            VXCORE_OK);
  ASSERT(nlohmann::json::parse(attachments_after.value) ==
         nlohmann::json::parse(attachments_before.value));
  ASSERT_EQ(
      vxcore_node_get_attachments_folder(context, notebook, output.value, &assets_after.value),
      VXCORE_OK);
  ASSERT_EQ(std::string(assets_after.value), std::string(assets.value));
  ASSERT_EQ(vxcore_tag_find_files(context, notebook, "[\"kept\",\"second\"]", "AND", &tagged.value),
            VXCORE_OK);
  const auto tagged_files = nlohmann::json::parse(tagged.value);
  ASSERT_EQ(tagged_files["matchCount"], 1);
  ASSERT_EQ(tagged_files["matches"][0]["fileName"], "source.md");
  ASSERT_EQ(vxcore_buffer_close(context, protected_buffer.value), VXCORE_OK);
  ASSERT_EQ(assert_unprotected_note_writable(fixture, file.value, "source.md", dirty), 0);
  ASSERT(encryption_file_tree(assets.value) == assets_before);
  ASSERT_EQ(read_file_content(fixture.key_path()), "unrelated corrupt legacy vault");
  return 0;
}

int test_encryption_unprotect_persisted_and_empty_body() {
  struct BodyCase {
    const char *name;
    const char *editor;
    const char *renamed;
    std::string body;
    bool empty_override;
  };
  const BodyCase cases[] = {
      {"text.txt", "text", "renamed.txt.VnE", std::string("text\0with NUL\r\n", 15), false},
      {"map.emind", "mindmap", nullptr, "{\r\n\"root\":{\"text\":\"persisted map\"}}\r\n", false},
      {"empty.txt", "text", nullptr, "this must not survive the explicit empty override\r\n",
       true}};
  for (const auto &item : cases) {
    EncryptionFixture fixture;
    ASSERT_EQ(fixture.error, VXCORE_OK);
    const auto context = fixture.context.value;
    const auto notebook = fixture.notebook_id.value;
    ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
    EncryptionTestString file;
    ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", item.name, item.editor,
                                            item.body.data(), item.body.size(), &file.value),
              VXCORE_OK);
    const std::string original = std::string(item.name) + ".vne";
    std::string selected = original;
    if (item.renamed) {
      ASSERT_EQ(vxcore_node_rename(context, notebook, original.c_str(), item.renamed), VXCORE_OK);
      selected = item.renamed;
    }
    const auto target = selected.substr(0, selected.size() - 4);
    const auto hash = encryption_sha256(read_file_content(fixture.path + "/" + selected));
    EncryptionTestString output;
    const char empty_body = '\0';
    ASSERT_EQ(vxcore_encryption_unprotect_note(context, notebook, selected.c_str(),
                                               item.empty_override ? &empty_body : nullptr, 0,
                                               hash.c_str(), &output.value),
              VXCORE_OK);
    ASSERT_EQ(std::string(output.value), target);
    const auto expected = item.empty_override ? std::string() : item.body;
    ASSERT_TRUE(path_exists(fixture.path + "/" + target));
    ASSERT_EQ(read_file_content(fixture.path + "/" + target), expected);
    ASSERT_FALSE(path_exists(fixture.path + "/" + selected));
    if (item.renamed) ASSERT_FALSE(path_exists(fixture.path + "/" + item.name));
    EncryptionTestString type;
    const auto suffix = target.substr(target.find_last_of('.') + 1);
    ASSERT_EQ(vxcore_filetype_get_by_suffix(context, suffix.c_str(), &type.value), VXCORE_OK);
    const std::string type_name = nlohmann::json::parse(type.value)["name"];
    ASSERT_EQ(type_name, std::string(item.editor) == "mindmap" ? "MindMap" : "Text");
    ASSERT_EQ(assert_unprotected_note_writable(fixture, file.value, target, expected), 0);
  }
  return 0;
}

int assert_unprotect_rejected(EncryptionFixture &fixture, const char *path, const void *body,
                              size_t size, const char *hash, VxCoreError expected) {
  const auto before = encryption_file_tree(fixture.path);
  char sentinel = 0;
  char *output = &sentinel;
  const auto result = vxcore_encryption_unprotect_note(
      fixture.context.value, fixture.notebook_id.value, path, body, size, hash, &output);
  ASSERT_EQ(result, expected);
  ASSERT_NULL(output);
  ASSERT(encryption_file_tree(fixture.path) == before);
  return 0;
}

int test_encryption_unprotect_rejects_unsafe_conversion() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString file;
  const std::string body = "# authenticated original\r\n";
  const std::string dirty = "caller override must never bypass authentication\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "unsafe.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  const auto source = fixture.path + "/unsafe.md.vne";
  const auto original = read_file_content(source);
  const auto digest = encryption_sha256(original);
  const auto assets = fixture.path + "/vx_assets/" + file.value;
  create_directory(assets);
  write_file(assets + "/image.png", "unchanged image");
  write_file(assets + "/comments.json", "{\"comments\":[\"unchanged\"]}");
  auto reject = [&](const char *path, const char *hash, VxCoreError error) {
    return assert_unprotect_rejected(fixture, path, dirty.data(), dirty.size(), hash, error);
  };
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  ASSERT_EQ(reject("unsafe.md.vne", digest.c_str(), VXCORE_ERR_ENCRYPTION_LOCKED), 0);
  const auto locked_tree = encryption_file_tree(fixture.path);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "unsafe.md.vne", "wrong password", 14),
            VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
  ASSERT(encryption_file_tree(fixture.path) == locked_tree);
  ASSERT_EQ(reject("unsafe.md.vne", digest.c_str(), VXCORE_ERR_ENCRYPTION_LOCKED), 0);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "unsafe.md.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  ASSERT_EQ(reject(nullptr, digest.c_str(), VXCORE_ERR_NULL_POINTER), 0);
  ASSERT_EQ(reject("unsafe.md.vne", nullptr, VXCORE_ERR_NULL_POINTER), 0);
  ASSERT_EQ(assert_unprotect_rejected(fixture, "unsafe.md.vne", nullptr, 1, digest.c_str(),
                                      VXCORE_ERR_NULL_POINTER),
            0);
  ASSERT_EQ(reject("unsafe.md.vne", "not-a-digest", VXCORE_ERR_INVALID_PARAM), 0);
  const auto plaintext_digest = encryption_sha256(body);
  ASSERT_EQ(reject("unsafe.md.vne", plaintext_digest.c_str(), VXCORE_ERR_FILE_CHANGED_OUTSIDE), 0);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  ASSERT_EQ(reject("unsafe.md.vne", digest.c_str(), VXCORE_ERR_READ_ONLY), 0);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);

  auto tampered = original;
  tampered.back() ^= 1;
  const std::pair<std::string, VxCoreError> damaged[] = {
      {tampered, VXCORE_ERR_ENCRYPTION_AUTH_FAILED},
      {original.substr(0, original.size() - 1), VXCORE_ERR_ENCRYPTION_FORMAT},
      {original + "trailing ciphertext bytes", VXCORE_ERR_ENCRYPTION_FORMAT}};
  for (const auto &item : damaged) {
    write_file(source, item.first);
    const auto hash = encryption_sha256(item.first);
    ASSERT_EQ(reject("unsafe.md.vne", hash.c_str(), item.second), 0);
  }
  write_file(source, original);
  EncryptionSnapshotFixture codec;
  std::string payload;
  ASSERT_EQ(codec.load(fixture, original, payload), 0);
  const nlohmann::json legacy = {
      {"editorType", "markdown"},
      {"resources", nlohmann::json::array({{{"resourceId", "11111111-1111-4111-8111-111111111111"},
                                            {"objectId", "22222222-2222-4222-8222-222222222222"},
                                            {"name", "legacy.png"},
                                            {"mediaType", "image/png"},
                                            {"role", "image"}}})}};
  for (const auto &manifest : {legacy.dump(), std::string("{\"editorType\":\"text\"}"),
                               std::string("{\"editorType\":\"pdf\"}"), std::string("{}")}) {
    std::string encoded;
    ASSERT_EQ(codec.encode(body, manifest, encoded), 0);
    write_file(source, encoded);
    const auto hash = encryption_sha256(encoded);
    ASSERT_EQ(reject("unsafe.md.vne", hash.c_str(), VXCORE_ERR_ENCRYPTION_FORMAT), 0);
  }
  write_file(source, original);
  EncryptionTestString configured;
  ASSERT_EQ(vxcore_filetype_list(context, &configured.value), VXCORE_OK);
  auto types = nlohmann::json::parse(configured.value);
  for (auto &type : types) {
    if (type["name"] == "Markdown") type["suffixes"] = nlohmann::json::array({"markdown"});
    if (type["name"] == "Text") type["suffixes"].push_back("md");
  }
  ASSERT_EQ(vxcore_filetype_set(context, types.dump().c_str()), VXCORE_OK);
  ASSERT_EQ(reject("unsafe.md.vne", digest.c_str(), VXCORE_ERR_UNSUPPORTED), 0);
  ASSERT_EQ(vxcore_filetype_set(context, configured.value), VXCORE_OK);

  // Vault damage cannot influence an authenticated self-contained source.
  write_file(fixture.key_path(), "unrelated corrupt key envelope");
  EncryptionTestString raw_notebook;
  const auto raw_path = fs_path_to_utf8(fixture.directory.path() / "raw-notebook");
  ASSERT_EQ(vxcore_notebook_create(context, raw_path.c_str(), "{\"name\":\"Raw\"}",
                                   VXCORE_NOTEBOOK_RAW, &raw_notebook.value),
            VXCORE_OK);
  write_file(raw_path + "/outside.md.vne", original);
  const auto raw_before = encryption_file_tree(raw_path);
  EncryptionTestString raw_output;
  ASSERT_EQ(
      vxcore_encryption_unprotect_note(context, raw_notebook.value, "outside.md.vne", dirty.data(),
                                       dirty.size(), digest.c_str(), &raw_output.value),
      VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(raw_output.value);
  ASSERT(encryption_file_tree(raw_path) == raw_before);
  EncryptionTestString ordinary, folder, missing;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "ordinary.md", &ordinary.value), VXCORE_OK);
  write_file(fixture.path + "/ordinary.md", body);
  ASSERT_EQ(reject("ordinary.md", plaintext_digest.c_str(), VXCORE_ERR_INVALID_PARAM), 0);
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "folder.md.vne", &folder.value), VXCORE_OK);
  ASSERT_EQ(reject("folder.md.vne", digest.c_str(), VXCORE_ERR_INVALID_PARAM), 0);
  write_file(fixture.path + "/unindexed.md.vne", original);
  ASSERT_EQ(reject("unindexed.md.vne", digest.c_str(), VXCORE_ERR_NOT_FOUND), 0);
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "broken.md.vne", &missing.value), VXCORE_OK);
  write_file(fixture.path + "/broken.md.vne", original);
  ASSERT_EQ(reject("broken.md.vne", digest.c_str(), VXCORE_ERR_ENCRYPTION_FORMAT), 0);
  const auto outside = fs_path_to_utf8(fixture.directory.path() / "outside.md.vne");
  write_file(outside, original);
  for (const auto &path :
       {std::string("../unsafe.md.vne"), std::string("vx_notebook/encryption.vne"), outside,
        std::string("unsafe.md.vne/child.vne")}) {
    ASSERT_EQ(reject(path.c_str(), digest.c_str(), VXCORE_ERR_INVALID_PARAM), 0);
    ASSERT_EQ(read_file_content(outside), original);
  }

  // A protected source reached through a junction/symlink must not escape the notebook.
  EncryptionTestString linked_folder, linked_file;
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Linked", &linked_folder.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "Linked", "private.md", "markdown",
                                          body.data(), body.size(), &linked_file.value),
            VXCORE_OK);
  const auto linked = utf8_to_fs_path(fixture.path) / "Linked";
  const auto physical = fixture.directory.path() / "escaped-content";
  std::error_code ec;
  std::filesystem::rename(linked, physical, ec);
  ASSERT_FALSE(ec);
  fixture.link.path = fs_path_to_utf8(linked);
  ASSERT_TRUE(vxcore_test::create_junction(fs_path_to_utf8(physical), fixture.link.path));
  const auto physical_before = encryption_file_tree(fs_path_to_utf8(physical));
  const auto linked_hash =
      encryption_sha256(read_file_content(fs_path_to_utf8(physical / "private.md.vne")));
  ASSERT_EQ(reject("Linked/private.md.vne", linked_hash.c_str(), VXCORE_ERR_INVALID_PARAM), 0);
  ASSERT(encryption_file_tree(fs_path_to_utf8(physical)) == physical_before);
  ASSERT_EQ(read_file_content(fixture.key_path()), "unrelated corrupt key envelope");
  return 0;
}

int test_encryption_unprotect_conflicts_and_backups() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString file;
  const std::string body = "persisted body\r\n";
  const std::string dirty = "authoritative captured body\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "conflict.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  const auto target = fixture.path + "/conflict.md";
  const auto source = target + ".vne";
  const auto ciphertext = read_file_content(source);
  const auto hash = encryption_sha256(ciphertext);
  auto reject = [&](const void *override_body, size_t size, VxCoreError error) {
    return assert_unprotect_rejected(fixture, "conflict.md.vne", override_body, size, hash.c_str(),
                                     error);
  };
  for (const auto &occupied : {std::string("unrelated destination\r\n"), dirty}) {
    write_file(target, occupied);
    ASSERT_EQ(reject(dirty.data(), dirty.size(), VXCORE_ERR_ALREADY_EXISTS), 0);
    ASSERT_EQ(read_file_content(target), occupied);
    ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(target)));
  }
  write_file(target + ".vswp", "unrelated ordinary recovery backup");
  ASSERT_EQ(reject(dirty.data(), dirty.size(), VXCORE_ERR_ALREADY_EXISTS), 0);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(target + ".vswp")));
  EncryptionTestString collision;
  ASSERT_EQ(vxcore_file_create(context, notebook, "", "conflict.md", &collision.value), VXCORE_OK);
  ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(target)));
  ASSERT_EQ(reject(dirty.data(), dirty.size(), VXCORE_ERR_ALREADY_EXISTS), 0);
  ASSERT_EQ(vxcore_node_unindex(context, notebook, "conflict.md"), VXCORE_OK);

  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, dirty.data(), dirty.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_OK);
  const auto backup = read_file_content(source + ".vswp");
  ASSERT_EQ(backup.substr(0, 8), std::string("VNOTEE1\0", 8));
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  write_file(source + ".vswp", backup);
  ASSERT_EQ(reject(nullptr, 0, VXCORE_ERR_INVALID_STATE), 0);
  // The hash captured by preparation must still identify the selected ciphertext at apply.
  write_file(source, ciphertext + "external replacement");
  ASSERT_EQ(reject(dirty.data(), dirty.size(), VXCORE_ERR_FILE_CHANGED_OUTSIDE), 0);
  ASSERT_FALSE(path_exists(target));
  write_file(source, ciphertext);
  write_file(fixture.path + "/unrelated.md.vswp", "unrelated backup is not transaction-owned");
  EncryptionTestString output;
  ASSERT_EQ(vxcore_encryption_unprotect_note(context, notebook, "conflict.md.vne", dirty.data(),
                                             dirty.size(), hash.c_str(), &output.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(output.value), "conflict.md");
  ASSERT_EQ(read_file_content(target), dirty);
  ASSERT_FALSE(path_exists(source));
  ASSERT_FALSE(path_exists(source + ".vswp"));
  ASSERT_FALSE(path_exists(target + ".vswp"));
  ASSERT_EQ(read_file_content(fixture.path + "/unrelated.md.vswp"),
            "unrelated backup is not transaction-owned");
  ASSERT_EQ(assert_unprotected_note_writable(fixture, file.value, "conflict.md", dirty), 0);
  return 0;
}

enum class UnprotectRecoveryState {
  Prepared,
  PublishedBody,
  PublishedConfig,
  CommittedPartial,
  CommittedClean,
  StagingOnly
};

// Build interruption boundaries on disk while closed, then exercise public notebook-open
// recovery with a fresh context. Hashes come from real vx.json/ciphertext bytes, not a mock.
struct UnprotectRecoveryFixture {
  EncryptionFixture notebook;
  EncryptionTestString file;
  std::string config_path;
  std::string source_path;
  std::string target_path;
  std::string directory;
  std::string stage_path;
  std::string before_config;
  std::string after_config;
  std::string source_bytes;
  std::string backup_bytes;
  std::string key_bytes;
  std::string assets_path;
  std::map<std::string, std::string> assets_before;
  const std::string body =
      std::string("\xEF\xBB\xBF# authorized recovered body\r\n") + std::string("NUL\0tail\r\n", 10);
  nlohmann::json journal;

  int prepare(UnprotectRecoveryState state) {
    ASSERT_EQ(notebook.error, VXCORE_OK);
    const auto context = notebook.context.value;
    const auto notebook_id = notebook.notebook_id.value;
    ASSERT_EQ(initialize_legacy_encryption(notebook), 0);
    const std::string original = "# protected before interruption\r\n";
    ASSERT_EQ(vxcore_encryption_create_note(context, notebook_id, "", "recovery.md", "markdown",
                                            original.data(), original.size(), &file.value),
              VXCORE_OK);
    ASSERT_EQ(vxcore_tag_create(context, notebook_id, "recovery"), VXCORE_OK);
    ASSERT_EQ(vxcore_file_update_tags(context, notebook_id, "recovery.md.vne", "[\"recovery\"]"),
              VXCORE_OK);
    source_path = notebook.path + "/recovery.md.vne";
    target_path = notebook.path + "/recovery.md";
    config_path = notebook.path + "/vx_notebook/contents/vx.json";
    EncryptionTestString buffer, attachment_name, assets;
    ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
    const void *data = nullptr;
    size_t size = 0;
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
    const auto imported = fs_path_to_utf8(notebook.directory.path() / "recovery-attachment.txt");
    write_file(imported, "retained attachment\r\n");
    ASSERT_EQ(vxcore_buffer_insert_attachment(context, buffer.value, imported.c_str(),
                                              &attachment_name.value),
              VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_get_assets_folder(context, buffer.value, &assets.value), VXCORE_OK);
    assets_path = assets.value;
    write_file(assets_path + "/comments.json", "{\"comments\":[\"retained\"]}");
    ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, body.data(), body.size()),
              VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_OK);
    backup_bytes = read_file_content(source_path + ".vswp");
    ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
    write_file(source_path + ".vswp", backup_bytes);
    ASSERT_EQ(make_legacy_note(notebook, source_path), 0);
    ASSERT_EQ(make_legacy_note(notebook, source_path + ".vswp"), 0);
    source_bytes = read_file_content(source_path);
    backup_bytes = read_file_content(source_path + ".vswp");
    ASSERT_EQ(vxcore_notebook_close(context, notebook_id), VXCORE_OK);
    ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
    vxcore_context_destroy(notebook.context.value);
    notebook.context.value = nullptr;
    write_file(source_path + ".vswp", backup_bytes);
    before_config = read_file_content(config_path);
    key_bytes = read_file_content(notebook.key_path());
    assets_before = encryption_file_tree(assets_path);
    auto config = nlohmann::json::parse(before_config);
    ASSERT_EQ(config["files"].size(), size_t(1));
    ASSERT_EQ(config["files"][0]["id"], file.value);
    ASSERT_EQ(config["files"][0]["metadata"]["encrypted"], true);
    const auto modified = config["modifiedUtc"].get<int64_t>() + 1000;
    config["modifiedUtc"] = modified;
    config["files"][0]["name"] = "recovery.md";
    config["files"][0]["modifiedUtc"] = modified;
    config["files"][0]["metadata"].erase("encrypted");
    config["files"][0]["metadata"].erase("editorType");
    after_config = config.dump(2);
    const std::string transaction_id = "33333333-3333-4333-8333-333333333333";
    const std::string object_id = "44444444-4444-4444-8444-444444444444";
    const auto header = nlohmann::json::parse(
        source_bytes.substr(12, EncryptionSnapshotFixture::little32(source_bytes, 8)));
    ASSERT_NE(header["documentId"], file.value);
    directory = notebook.path + "/vx_notebook/vx_transfer/encryption/" + transaction_id;
    stage_path = directory + "/" + object_id + ".plain";
    create_directory(directory);
    write_file(stage_path, body);
    const auto absolute = [](const std::string &path) {
      return std::filesystem::weakly_canonical(utf8_to_fs_path(path)).generic_u8string();
    };
    journal = {
        {"version", 3},
        {"operation", "unprotect"},
        {"transactionId", transaction_id},
        {"notebookId", notebook_id},
        {"phase", "prepared"},
        {"parentPath", "."},
        {"sourcePath", "recovery.md.vne"},
        {"targetPath", "recovery.md"},
        {"fileId", file.value},
        {"documentId", header["documentId"]},
        {"editorType", "markdown"},
        {"modifiedUtc", modified},
        {"beforeConfigSha256", encryption_sha256(before_config)},
        {"afterConfigSha256", encryption_sha256(after_config)},
        {"objects", nlohmann::json::array({{{"objectId", object_id},
                                            {"kind", "plaintext"},
                                            {"sha256", encryption_sha256(body)}}})},
        {"preconditions",
         nlohmann::json::array(
             {{{"path", absolute(notebook.key_path())}, {"sha256", encryption_sha256(key_bytes)}},
              {{"path", absolute(source_path)}, {"sha256", encryption_sha256(source_bytes)}},
              {{"path", absolute(source_path + ".vswp")},
               {"sha256", encryption_sha256(backup_bytes)}}})},
        {"cleanup",
         nlohmann::json::array(
             {{{"path", "recovery.md.vne"}, {"sha256", encryption_sha256(source_bytes)}},
              {{"path", "recovery.md.vne.vswp"}, {"sha256", encryption_sha256(backup_bytes)}}})}};
    if (state != UnprotectRecoveryState::Prepared && state != UnprotectRecoveryState::StagingOnly) {
      write_file(target_path, body);
      journal["phase"] = "publishing";
    }
    if (state == UnprotectRecoveryState::PublishedConfig ||
        state == UnprotectRecoveryState::CommittedPartial ||
        state == UnprotectRecoveryState::CommittedClean) {
      write_file(config_path, after_config);
    }
    if (state == UnprotectRecoveryState::CommittedPartial ||
        state == UnprotectRecoveryState::CommittedClean) {
      journal["phase"] = "committed";
      ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(source_path)));
      ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(stage_path)));
      if (state == UnprotectRecoveryState::CommittedClean) {
        ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(source_path + ".vswp")));
      }
    }
    if (state != UnprotectRecoveryState::StagingOnly) {
      write_file(directory + "/journal.json", journal.dump());
    }
    ASSERT_EQ(vxcore_context_create(nullptr, &notebook.context.value), VXCORE_OK);
    return 0;
  }
};

int test_encryption_unprotect_recovery() {
  for (const auto state :
       {UnprotectRecoveryState::Prepared, UnprotectRecoveryState::PublishedBody,
        UnprotectRecoveryState::PublishedConfig, UnprotectRecoveryState::CommittedPartial,
        UnprotectRecoveryState::CommittedClean}) {
    UnprotectRecoveryFixture fixture;
    ASSERT_EQ(fixture.prepare(state), 0);
    EncryptionTestString reopened;
    ASSERT_EQ(vxcore_notebook_open(fixture.notebook.context.value, fixture.notebook.path.c_str(),
                                   &reopened.value),
              VXCORE_OK);
    ASSERT_EQ(std::string(reopened.value), std::string(fixture.notebook.notebook_id.value));
    ASSERT_EQ(encryption_status(fixture.notebook.context.value, reopened.value)["unlocked"], false);
    ASSERT_EQ(read_file_content(fixture.target_path), fixture.body);
    ASSERT_FALSE(path_exists(fixture.source_path));
    ASSERT_FALSE(path_exists(fixture.source_path + ".vswp"));
    ASSERT_FALSE(path_exists(fixture.target_path + ".vswp"));
    ASSERT_FALSE(path_exists(fixture.directory));
    ASSERT_TRUE(std::filesystem::is_empty(utf8_to_fs_path(fixture.directory).parent_path()));
    ASSERT_EQ(read_file_content(fixture.config_path), fixture.after_config);
    ASSERT_EQ(read_file_content(fixture.notebook.key_path()), fixture.key_bytes);
    ASSERT(encryption_file_tree(fixture.assets_path) == fixture.assets_before);
    EncryptionTestString attachments, tagged;
    ASSERT_EQ(vxcore_node_list_attachments(fixture.notebook.context.value, reopened.value,
                                           "recovery.md", &attachments.value),
              VXCORE_OK);
    ASSERT(nlohmann::json::parse(attachments.value) ==
           nlohmann::json::array({"recovery-attachment.txt"}));
    ASSERT_EQ(vxcore_tag_find_files(fixture.notebook.context.value, reopened.value,
                                    "[\"recovery\"]", "AND", &tagged.value),
              VXCORE_OK);
    const auto tags = nlohmann::json::parse(tagged.value);
    ASSERT_EQ(tags["matchCount"], 1);
    ASSERT_EQ(tags["matches"][0]["fileName"], "recovery.md");
    ASSERT_EQ(assert_unprotected_note_writable(fixture.notebook, fixture.file.value, "recovery.md",
                                               fixture.body),
              0);
    const auto saved = read_file_content(fixture.target_path);
    // Restart preserves the local index; explicit notebook close removes it.
    vxcore_context_destroy(fixture.notebook.context.value);
    fixture.notebook.context.value = nullptr;
    ASSERT_EQ(vxcore_context_create(nullptr, &fixture.notebook.context.value), VXCORE_OK);
    EncryptionTestString reopened_again;
    ASSERT_EQ(vxcore_notebook_open(fixture.notebook.context.value, fixture.notebook.path.c_str(),
                                   &reopened_again.value),
              VXCORE_OK);
    ASSERT_EQ(assert_unprotected_note_writable(fixture.notebook, fixture.file.value, "recovery.md",
                                               saved),
              0);
  }
  UnprotectRecoveryFixture orphan;
  ASSERT_EQ(orphan.prepare(UnprotectRecoveryState::StagingOnly), 0);
  EncryptionTestString reopened;
  ASSERT_EQ(vxcore_notebook_open(orphan.notebook.context.value, orphan.notebook.path.c_str(),
                                 &reopened.value),
            VXCORE_OK);
  ASSERT_FALSE(path_exists(orphan.directory));
  ASSERT_FALSE(path_exists(orphan.target_path));
  ASSERT_EQ(read_file_content(orphan.source_path), orphan.source_bytes);
  ASSERT_EQ(read_file_content(orphan.source_path + ".vswp"), orphan.backup_bytes);
  ASSERT_EQ(read_file_content(orphan.config_path), orphan.before_config);
  ASSERT_EQ(read_file_content(orphan.notebook.key_path()), orphan.key_bytes);
  ASSERT(encryption_file_tree(orphan.assets_path) == orphan.assets_before);
  ASSERT_EQ(encryption_status(orphan.notebook.context.value, reopened.value,
                              "recovery.md.vne")["encrypted"],
            true);
  ASSERT_EQ(encryption_status(orphan.notebook.context.value, reopened.value)["unlocked"], false);
  return 0;
}

int test_encryption_unprotect_recovery_rejects_changed_inputs() {
  enum class Changed {
    Target,
    TargetBackup,
    Config,
    Source,
    Backup,
    Key,
    Stage,
    MissingStage,
    WrongStageSuffix,
    SourcePath,
    TargetPath,
    ParentPath,
    CleanupPath,
    ConditionPath,
    DocumentId,
    ObjectKind,
    ExtraObject,
    ObjectId,
    Version,
    Operation,
    MissingOperation,
    VersionTwoOperation,
    ExtraKey,
    ExtraObjectKey,
    SourceMetadata,
    ResultMetadata,
    PublishedSource,
    PublishedBackup,
    PublishedKey,
    CommittedTarget
  };
  for (const auto changed : {Changed::Target,
                             Changed::TargetBackup,
                             Changed::Config,
                             Changed::Source,
                             Changed::Backup,
                             Changed::Key,
                             Changed::Stage,
                             Changed::MissingStage,
                             Changed::WrongStageSuffix,
                             Changed::SourcePath,
                             Changed::TargetPath,
                             Changed::ParentPath,
                             Changed::CleanupPath,
                             Changed::ConditionPath,
                             Changed::DocumentId,
                             Changed::ObjectKind,
                             Changed::ExtraObject,
                             Changed::ObjectId,
                             Changed::Version,
                             Changed::Operation,
                             Changed::MissingOperation,
                             Changed::VersionTwoOperation,
                             Changed::ExtraKey,
                             Changed::ExtraObjectKey,
                             Changed::SourceMetadata,
                             Changed::ResultMetadata,
                             Changed::PublishedSource,
                             Changed::PublishedBackup,
                             Changed::PublishedKey,
                             Changed::CommittedTarget}) {
    UnprotectRecoveryFixture fixture;
    const bool published = changed == Changed::PublishedSource ||
                           changed == Changed::PublishedBackup ||
                           changed == Changed::PublishedKey || changed == Changed::ResultMetadata;
    ASSERT_EQ(
        fixture.prepare(changed == Changed::CommittedTarget ? UnprotectRecoveryState::CommittedClean
                        : published ? UnprotectRecoveryState::PublishedConfig
                                    : UnprotectRecoveryState::Prepared),
        0);
    const auto outside = fs_path_to_utf8(fixture.notebook.directory.path() / "recovery-victim");
    write_file(outside, "outside must never be removed or replaced");
    switch (changed) {
      case Changed::Target:
      case Changed::CommittedTarget:
        write_file(fixture.target_path, "target appeared or changed after confirmation");
        break;
      case Changed::TargetBackup:
        write_file(fixture.target_path + ".vswp", "orphan ordinary backup");
        break;
      case Changed::Config:
        write_file(fixture.config_path, fixture.before_config + "\n");
        break;
      case Changed::Source:
      case Changed::PublishedSource:
        write_file(fixture.source_path, fixture.source_bytes + "changed source");
        break;
      case Changed::Backup:
      case Changed::PublishedBackup:
        write_file(fixture.source_path + ".vswp", fixture.backup_bytes + "changed backup");
        break;
      case Changed::Key:
      case Changed::PublishedKey:
        write_file(fixture.notebook.key_path(), fixture.key_bytes + "changed key");
        break;
      case Changed::Stage:
        write_file(fixture.stage_path, "changed staged plaintext");
        break;
      case Changed::MissingStage:
        ASSERT_TRUE(std::filesystem::remove(utf8_to_fs_path(fixture.stage_path)));
        break;
      case Changed::WrongStageSuffix:
        std::filesystem::rename(utf8_to_fs_path(fixture.stage_path),
                                utf8_to_fs_path(fixture.stage_path + ".vne"));
        break;
      case Changed::SourcePath:
        fixture.journal["sourcePath"] = "../recovery.md.vne";
        break;
      case Changed::TargetPath:
        fixture.journal["targetPath"] = "vx_notebook/recovery.md";
        break;
      case Changed::ParentPath:
        fixture.journal["parentPath"] = "other-parent";
        break;
      case Changed::CleanupPath:
        fixture.journal["cleanup"][0]["path"] =
            "vx_assets/" + std::string(fixture.file.value) + "/recovery-attachment.txt";
        break;
      case Changed::ConditionPath:
        fixture.journal["preconditions"][1]["path"] = outside;
        fixture.journal["preconditions"][1]["sha256"] =
            encryption_sha256(read_file_content(outside));
        break;
      case Changed::DocumentId:
        fixture.journal["documentId"] = fixture.file.value;
        break;
      case Changed::ObjectKind:
        fixture.journal["objects"][0]["kind"] = "note";
        break;
      case Changed::ExtraObject:
        fixture.journal["objects"].push_back(fixture.journal["objects"][0]);
        break;
      case Changed::ObjectId:
        fixture.journal["objects"][0]["objectId"] = "../recovery";
        break;
      case Changed::Version:
        fixture.journal["version"] = 99;
        break;
      case Changed::Operation:
        fixture.journal["operation"] = "decrypt-assets";
        break;
      case Changed::MissingOperation:
        fixture.journal.erase("operation");
        break;
      case Changed::VersionTwoOperation:
        fixture.journal["version"] = 2;
        break;
      case Changed::ExtraKey:
        fixture.journal["plaintext"] = "not permitted in a journal";
        break;
      case Changed::SourceMetadata: {
        auto config = nlohmann::json::parse(fixture.before_config);
        config["files"][0]["metadata"].erase("encrypted");
        const auto bytes = config.dump(2);
        write_file(fixture.config_path, bytes);
        fixture.journal["beforeConfigSha256"] = encryption_sha256(bytes);
        break;
      }
      case Changed::ResultMetadata: {
        auto config = nlohmann::json::parse(fixture.after_config);
        config["files"][0]["metadata"]["encrypted"] = true;
        const auto bytes = config.dump(2);
        write_file(fixture.config_path, bytes);
        fixture.journal["afterConfigSha256"] = encryption_sha256(bytes);
        break;
      }
      case Changed::ExtraObjectKey:
        fixture.journal["objects"][0]["path"] = outside;
        break;
    }
    write_file(fixture.directory + "/journal.json", fixture.journal.dump());
    const auto before = encryption_file_tree(fixture.notebook.path);
    EncryptionTestString reopened;
    const auto error = vxcore_notebook_open(fixture.notebook.context.value,
                                            fixture.notebook.path.c_str(), &reopened.value);
    ASSERT_EQ(error, VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED);
    ASSERT_NULL(reopened.value);
    ASSERT(encryption_file_tree(fixture.notebook.path) == before);
    ASSERT_EQ(read_file_content(outside), "outside must never be removed or replaced");
    ASSERT_TRUE(path_exists(fixture.directory + "/journal.json"));
    ASSERT(encryption_file_tree(fixture.assets_path) == fixture.assets_before);
  }
  return 0;
}

int test_encrypted_note_plaintext_assets() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  EncryptionTestString file, buffer;
  const std::string body = "# Protected body, ordinary resources\r\n";
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "assets.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  // Session restoration keeps the buffer ID without loading its body or keys.
  vxcore_context_destroy(context);
  fixture.context.value = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &fixture.context.value), VXCORE_OK);
  context = fixture.context.value;
  ASSERT_FALSE(encryption_status(context, notebook)["unlocked"].get<bool>());
  const void *unavailable = reinterpret_cast<const void *>(1);
  size_t unavailable_size = 1;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &unavailable, &unavailable_size),
            VXCORE_ERR_ENCRYPTION_LOCKED);
  ASSERT_NULL(unavailable);
  ASSERT_EQ(unavailable_size, size_t(0));
  // Resource operations borrow that existing, locked/unloaded buffer.
  const auto note_before = read_file_content(fixture.path + "/assets.md.vne");
  EncryptionTestString base, assets, attachments_folder;
  ASSERT_EQ(vxcore_buffer_get_resource_base_path(context, buffer.value, &base.value), VXCORE_OK);
  ASSERT_EQ(utf8_to_fs_path(base.value).lexically_normal(),
            utf8_to_fs_path(fixture.path).lexically_normal());
  ASSERT_EQ(vxcore_buffer_get_assets_folder(context, buffer.value, &assets.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_attachments_folder(context, buffer.value, &attachments_folder.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(assets.value), std::string(attachments_folder.value));
  const std::string prefix = "vx_assets/" + std::string(file.value) + "/";
  // Old encrypted-object magic in an asset is just bytes, never a decode route.
  const std::string image = std::string("VNOTEE1\0", 8) + "ordinary image bytes\r\n";
  EncryptionTestString image_path;
  ASSERT_EQ(vxcore_buffer_insert_asset_raw(context, buffer.value, "named image.png", image.data(),
                                           image.size(), &image_path.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(image_path.value), prefix + "named image.png");
  ASSERT_EQ(read_file_content(fixture.path + "/" + image_path.value), image);
  const auto imported = fs_path_to_utf8(fixture.directory.path() / "salary.txt");
  const std::string attachment("ordinary\0attachment\r\n", 21);
  write_file(imported, attachment);
  EncryptionTestString attachment_name, copied_path, listed;
  ASSERT_EQ(vxcore_buffer_insert_attachment(context, buffer.value, imported.c_str(),
                                            &attachment_name.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(attachment_name.value), "salary.txt");
  const auto image_source = fs_path_to_utf8(fixture.directory.path() / "copied.png");
  write_file(image_source, image);
  ASSERT_EQ(
      vxcore_buffer_insert_asset(context, buffer.value, image_source.c_str(), &copied_path.value),
      VXCORE_OK);
  ASSERT_EQ(std::string(copied_path.value), prefix + "copied.png");
  const std::string comments = "{\"comments\":[{\"text\":\"ordinary comment\"}]}\r\n";
  write_file(std::string(assets.value) + "/comments.json", comments);
  ASSERT_EQ(vxcore_buffer_list_attachments(context, buffer.value, &listed.value), VXCORE_OK);
  ASSERT(nlohmann::json::parse(listed.value) == nlohmann::json::array({"salary.txt"}));
  EncryptionResourceCapture capture;
  ASSERT_EQ(vxcore_buffer_read_resource(context, buffer.value, image_path.value,
                                        capture_encryption_resource, &capture),
            VXCORE_OK);
  ASSERT_EQ(capture.calls, 1);
  ASSERT_EQ(capture.bytes, image);
  const auto outside = fs_path_to_utf8(fixture.directory.path() / "outside.txt");
  write_file(outside, "must not read");
  ASSERT_EQ(vxcore_buffer_read_resource(context, buffer.value, "../outside.txt",
                                        capture_encryption_resource, &capture),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(capture.calls, 1);
  ASSERT_EQ(vxcore_buffer_read_resource(context, buffer.value, outside.c_str(),
                                        capture_encryption_resource, &capture),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(capture.calls, 1);
  const auto destination = fs_path_to_utf8(fixture.directory.path() / "exported.png");
  write_file(destination, "existing export");
  ASSERT_EQ(
      vxcore_buffer_export_resource(context, buffer.value, "../outside.txt", destination.c_str()),
      VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(read_file_content(destination), "existing export");
  const auto protected_destination = fixture.path + "/must-not-export.png";
  ASSERT_EQ(vxcore_buffer_export_resource(context, buffer.value, image_path.value,
                                          protected_destination.c_str()),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_FALSE(path_exists(protected_destination));
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, true), VXCORE_OK);
  const auto read_only_tree = encryption_file_tree(fixture.path);
  EncryptionTestString rejected;
  ASSERT_EQ(vxcore_buffer_insert_asset_raw(context, buffer.value, "blocked.png", image.data(),
                                           image.size(), &rejected.value),
            VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(rejected.value);
  ASSERT_EQ(
      vxcore_buffer_insert_asset(context, buffer.value, image_source.c_str(), &rejected.value),
      VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(rejected.value);
  ASSERT_EQ(
      vxcore_buffer_insert_attachment(context, buffer.value, imported.c_str(), &rejected.value),
      VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(rejected.value);
  ASSERT_EQ(vxcore_buffer_rename_attachment(context, buffer.value, "salary.txt", "renamed.txt",
                                            &rejected.value),
            VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(rejected.value);
  ASSERT_EQ(vxcore_buffer_delete_attachment(context, buffer.value, "salary.txt"),
            VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(vxcore_buffer_delete_asset(context, buffer.value, image_path.value),
            VXCORE_ERR_READ_ONLY);
  ASSERT(encryption_file_tree(fixture.path) == read_only_tree);
  ASSERT_EQ(vxcore_buffer_read_resource(context, buffer.value, (prefix + "comments.json").c_str(),
                                        capture_encryption_resource, &capture),
            VXCORE_OK);
  ASSERT_EQ(capture.bytes, comments);
  ASSERT_EQ(
      vxcore_buffer_export_resource(context, buffer.value, image_path.value, destination.c_str()),
      VXCORE_OK);
  ASSERT_EQ(read_file_content(destination), image);
  ASSERT(encryption_file_tree(fixture.path) == read_only_tree);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook, false), VXCORE_OK);
  EncryptionTestString renamed, renamed_list;
  ASSERT_EQ(vxcore_buffer_rename_attachment(context, buffer.value, "salary.txt", "renamed.txt",
                                            &renamed.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(renamed.value), "renamed.txt");
  ASSERT_FALSE(path_exists(std::string(assets.value) + "/salary.txt"));
  ASSERT_EQ(read_file_content(std::string(assets.value) + "/renamed.txt"), attachment);
  ASSERT_EQ(vxcore_buffer_list_attachments(context, buffer.value, &renamed_list.value), VXCORE_OK);
  ASSERT(nlohmann::json::parse(renamed_list.value) == nlohmann::json::array({"renamed.txt"}));
  ASSERT_EQ(vxcore_buffer_delete_attachment(context, buffer.value, "renamed.txt"), VXCORE_OK);
  ASSERT_FALSE(path_exists(std::string(assets.value) + "/renamed.txt"));
  ASSERT_EQ(vxcore_buffer_delete_asset(context, buffer.value, image_path.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_delete_asset(context, buffer.value, copied_path.value), VXCORE_OK);
  ASSERT_FALSE(path_exists(fixture.path + "/" + image_path.value));
  ASSERT_FALSE(path_exists(fixture.path + "/" + copied_path.value));
  EncryptionTestString empty;
  ASSERT_EQ(vxcore_buffer_list_attachments(context, buffer.value, &empty.value), VXCORE_OK);
  ASSERT(nlohmann::json::parse(empty.value) == nlohmann::json::array());
  ASSERT_EQ(read_file_content(std::string(assets.value) + "/comments.json"), comments);
  ASSERT_EQ(read_file_content(fixture.path + "/assets.md.vne"), note_before);
  ASSERT_FALSE(encryption_status(context, notebook)["unlocked"].get<bool>());
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  return 0;
}

int test_encryption_manifest_compatibility() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  const std::string body = "\xEF\xBB\xBF# authenticated body\r\n";
  EncryptionTestString file;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "manifest.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  const auto path = fixture.path + "/manifest.md.vne";
  EncryptionSnapshotFixture codec;
  std::string payload;
  ASSERT_EQ(codec.load(fixture, read_file_content(path), payload), 0);
  ASSERT_EQ(payload.substr(8, body.size()), body);
  const nlohmann::json manifest = {{"editorType", "markdown"}};
  ASSERT(nlohmann::json::parse(payload.substr(12 + body.size())) == manifest);
  std::string encoded;
  ASSERT_EQ(codec.encode(body, "{\"editorType\":\"markdown\",\"resources\":[]}", encoded), 0);
  write_file(path, encoded);
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  const auto saved = body + "new writer\r\n";
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, saved.data(), saved.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(codec.load(fixture, read_file_content(path), payload), 0);
  ASSERT(nlohmann::json::parse(payload.substr(12 + saved.size())) == manifest);
  const nlohmann::json resource = {{"resourceId", "11111111-1111-4111-8111-111111111111"},
                                   {"objectId", "22222222-2222-4222-8222-222222222222"},
                                   {"name", "old-encrypted.png"},
                                   {"mediaType", "image/png"},
                                   {"role", "image"}};
  const nlohmann::json legacy = {{"editorType", "markdown"},
                                 {"resources", nlohmann::json::array({resource})}};
  ASSERT_EQ(codec.encode(body, legacy.dump(), encoded), 0);
  write_file(path, encoded);
  EncryptionTestString rejected;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &rejected.value),
            VXCORE_ERR_ENCRYPTION_FORMAT);
  ASSERT_NULL(rejected.value);
  ASSERT_EQ(read_file_content(path), encoded);
  ASSERT_FALSE(path_exists(path + ".vswp"));
  return 0;
}

int test_encryption_note_and_backup_tamper() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  const std::string body = "# authenticated multi-record body\r\n" + std::string(70000, 'x');
  EncryptionTestString file, buffer;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "tamper.md", "markdown",
                                          body.data(), body.size(), &file.value),
            VXCORE_OK);
  const auto path = fixture.path + "/tamper.md.vne";
  const auto original = read_file_content(path);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  const auto recovered = body + "\r\nbackup";
  ASSERT_EQ(
      vxcore_buffer_set_content_raw(context, buffer.value, recovered.data(), recovered.size()),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_OK);
  const auto backup = read_file_content(path + ".vswp");
  auto damaged_backup = backup;
  damaged_backup.back() ^= 1;
  write_file(path + ".vswp", damaged_backup);
  ASSERT_EQ(vxcore_buffer_recover_backup(context, buffer.value), VXCORE_ERR_ENCRYPTION_AUTH_FAILED);
  ASSERT_EQ(read_file_content(path), original);
  ASSERT_EQ(read_file_content(path + ".vswp"), damaged_backup);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), recovered);
  write_file(path + ".vswp", backup);
  ASSERT_EQ(vxcore_buffer_recover_backup(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  auto tampered = original;
  tampered.back() ^= 1;
  const std::pair<std::string, VxCoreError> failures[] = {
      {tampered, VXCORE_ERR_ENCRYPTION_AUTH_FAILED},
      {original.substr(0, original.size() - 1), VXCORE_ERR_ENCRYPTION_FORMAT},
      {original + "trailing bytes", VXCORE_ERR_ENCRYPTION_FORMAT}};
  for (const auto &failure : failures) {
    write_file(path, failure.first);
    EncryptionTestString rejected;
    ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &rejected.value), failure.second);
    ASSERT_NULL(rejected.value);
    ASSERT_EQ(read_file_content(path), failure.first);
    ASSERT_FALSE(path_exists(path + ".vswp"));
  }
  write_file(path, original);
  EncryptionTestString restored;
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &restored.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, restored.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  ASSERT_EQ(vxcore_buffer_close(context, restored.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  return 0;
}

int test_encrypted_folder_transfer_mixed_contexts() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_legacy_encryption(fixture), 0);
  EncryptionTestString folder, legacy, first, second, destination, anchor;
  ASSERT_EQ(vxcore_folder_create(context, notebook, "", "Mixed", &folder.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "Mixed", "legacy.txt", "text",
                                          "legacy content", 14, &legacy.value),
            VXCORE_OK);
  ASSERT_EQ(make_legacy_note(fixture, fixture.path + "/Mixed/legacy.txt.vne"), 0);
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "Mixed", "first.txt", "text",
                                          "first context", 13, &first.value),
            VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "Mixed", "second.txt", "text",
                                          "second context", 14, &second.value),
            VXCORE_OK);
  const auto destination_path = fs_path_to_utf8(fixture.directory.path() / "mixed-destination");
  ASSERT_EQ(vxcore_notebook_create(context, destination_path.c_str(), "{\"name\":\"Destination\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &destination.value),
            VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, destination.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, destination.value, "", "anchor.txt", "text",
                                          "destination", 11, &anchor.value),
            VXCORE_OK);
  const auto destination_key =
      encrypted_header(read_file_content(destination_path + "/anchor.txt.vne"));
  ASSERT_FALSE(path_exists(destination_path + "/vx_notebook/encryption.vne"));
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  for (const auto *path : {"Mixed/legacy.txt.vne", "Mixed/second.txt.vne"}) {
    ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, path, kEncryptionPassword.data(),
                                            kEncryptionPassword.size()),
              VXCORE_OK);
  }
  ASSERT_EQ(vxcore_encryption_unlock_note(context, destination.value, "anchor.txt.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  const auto source_before = encryption_file_tree(fixture.path + "/Mixed");
  const auto destination_before = encryption_file_tree(destination_path);
  const nlohmann::json options = {{"operation", "copy"},
                                  {"conflictPolicy", "rename"},
                                  {"timestampPolicy", "reset"},
                                  {"createMissingTags", true},
                                  {"preserveRelativeLinks", true}};
  VxCoreNodeTransferHandle transfer = nullptr;
  ASSERT_EQ(vxcore_node_transfer_prepare(context, notebook, "Mixed", destination.value, "",
                                         options.dump().c_str(), nullptr, nullptr, &transfer),
            VXCORE_ERR_ENCRYPTION_LOCKED);
  ASSERT_NULL(transfer);
  ASSERT(encryption_file_tree(fixture.path + "/Mixed") == source_before);
  ASSERT(encryption_file_tree(destination_path) == destination_before);
  ASSERT_EQ(vxcore_encryption_unlock_note(context, notebook, "Mixed/first.txt.vne",
                                          kEncryptionPassword.data(), kEncryptionPassword.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_node_transfer_prepare(context, notebook, "Mixed", destination.value, "",
                                         options.dump().c_str(), nullptr, nullptr, &transfer),
            VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
  EncryptionTestString result;
  ASSERT_EQ(vxcore_node_transfer_commit(context, transfer, &result.value), VXCORE_OK);
  const auto committed = nlohmann::json::parse(result.value);
  ASSERT(committed.at("status") == "copied");
  const auto batch = committed.at("eventBatchId").get<std::string>();
  ASSERT_EQ(vxcore_node_transfer_dispatch_events(context, batch.c_str()), VXCORE_OK);
  const std::pair<const char *, const char *> notes[] = {{"legacy.txt.vne", "legacy content"},
                                                         {"first.txt.vne", "first context"},
                                                         {"second.txt.vne", "second context"}};
  for (const auto &note : notes) {
    const auto relative =
        committed.at("destinationRelativePath").get<std::string>() + "/" + note.first;
    const auto header = encrypted_header(read_file_content(destination_path + "/" + relative));
    const auto source_header = encrypted_header(source_before.at(note.first));
    ASSERT(header.at("version") == 2);
    ASSERT(header.at("notebookKeyId") == destination_key.at("notebookKeyId"));
    ASSERT(header.at("documentId") != source_header.at("documentId"));
    EncryptionTestString buffer;
    ASSERT_EQ(vxcore_buffer_open(context, destination.value, relative.c_str(), &buffer.value),
              VXCORE_OK);
    const void *data = nullptr;
    size_t size = 0;
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
    ASSERT_EQ(std::string(static_cast<const char *>(data), size), note.second);
    ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  }
  ASSERT(encryption_file_tree(fixture.path + "/Mixed") == source_before);
  return 0;
}

int test_encrypted_note_transfer_plaintext_assets() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  const auto destination_path = fs_path_to_utf8(fixture.directory.path() / "transfer-destination");
  EncryptionTestString destination_id;
  ASSERT_EQ(vxcore_notebook_create(context, destination_path.c_str(), "{\"name\":\"Destination\"}",
                                   VXCORE_NOTEBOOK_BUNDLED, &destination_id.value),
            VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, destination_id.value, notebook), VXCORE_OK);
  EncryptionTestString file, buffer, assets;
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "source.md", "markdown", "", 0,
                                          &file.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, file.value, &buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, buffer.value, &data, &size), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_get_assets_folder(context, buffer.value, &assets.value), VXCORE_OK);
  const std::string image("\x89PNG\r\n\x1a\n\0image", 14);
  const std::string attachment = "ordinary spec bytes\r\n";
  const std::string comments = "{\"comments\":[{\"text\":\"ordinary transfer comment\"}]}\r\n";
  EncryptionTestString image_path, attachment_name;
  ASSERT_EQ(vxcore_buffer_insert_asset_raw(context, buffer.value, "image.png", image.data(),
                                           image.size(), &image_path.value),
            VXCORE_OK);
  const auto imported = fs_path_to_utf8(fixture.directory.path() / "spec.pdf");
  write_file(imported, attachment);
  ASSERT_EQ(vxcore_buffer_insert_attachment(context, buffer.value, imported.c_str(),
                                            &attachment_name.value),
            VXCORE_OK);
  ASSERT_EQ(std::string(attachment_name.value), "spec.pdf");
  write_file(std::string(assets.value) + "/comments.json", comments);
  const auto body_for = [](const std::string &id) {
    return std::string("\xEF\xBB\xBF# PRIVATE_TRANSFER_BODY\r\n") + "![image](vx_assets/" + id +
           "/image.png)\r\n" + "[attachment](vx_assets/" + id + "/spec.pdf)\r\n";
  };
  const auto body = body_for(file.value);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, buffer.value, body.data(), body.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context, buffer.value), VXCORE_OK);
  const auto backup_body = body + "Unsaved backup\r\n";
  ASSERT_EQ(
      vxcore_buffer_set_content_raw(context, buffer.value, backup_body.data(), backup_body.size()),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(context, buffer.value), VXCORE_OK);
  const auto source_path = fixture.path + "/source.md.vne";
  const auto source_ciphertext = read_file_content(source_path);
  const auto source_backup = read_file_content(source_path + ".vswp");
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  // A surviving crash backup must travel without needing an active editor.
  write_file(source_path + ".vswp", source_backup);
  const auto asset_tree = encryption_file_tree(assets.value);
  std::string copied_id;
  std::string moved_id;
  for (const auto *operation : {"copy", "move"}) {
    const bool copy = std::string(operation) == "copy";
    const std::string folder = copy ? "Copied" : "Moved";
    EncryptionTestString folder_id;
    ASSERT_EQ(
        vxcore_folder_create(context, destination_id.value, "", folder.c_str(), &folder_id.value),
        VXCORE_OK);
    const nlohmann::json options = {{"operation", operation},
                                    {"conflictPolicy", "rename"},
                                    {"timestampPolicy", copy ? "reset" : "preserve"},
                                    {"createMissingTags", true},
                                    {"preserveRelativeLinks", true}};
    VxCoreNodeTransferHandle transfer = nullptr;
    ASSERT_EQ(vxcore_node_transfer_prepare(context, notebook, "source.md.vne", destination_id.value,
                                           folder.c_str(), options.dump().c_str(), nullptr, nullptr,
                                           &transfer),
              VXCORE_OK);
    ASSERT_NOT_NULL(transfer);
    ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_ERR_INVALID_STATE);
    EncryptionTestString result;
    ASSERT_EQ(vxcore_node_transfer_commit(context, transfer, &result.value), VXCORE_OK);
    const auto committed = nlohmann::json::parse(result.value);
    ASSERT_EQ(committed["status"], copy ? "copied" : "moved");
    const auto id = committed["destinationNodeId"].get<std::string>();
    const auto relative = committed["destinationRelativePath"].get<std::string>();
    if (copy)
      ASSERT_NE(id, std::string(file.value));
    else
      ASSERT_EQ(id, std::string(file.value));
    ASSERT_EQ(relative, folder + "/source.md.vne");
    if (copy)
      copied_id = id;
    else {
      moved_id = id;
      ASSERT_NE(id, copied_id);
    }
    const auto batch_id = committed["eventBatchId"].get<std::string>();
    ASSERT_EQ(vxcore_node_transfer_dispatch_events(context, batch_id.c_str()), VXCORE_OK);
    const auto target = destination_path + "/" + relative;
    const auto target_assets = destination_path + "/" + folder + "/vx_assets/" + id;
    ASSERT(encryption_file_tree(target_assets) == asset_tree);
    ASSERT_EQ(read_file_content(target).substr(0, 8), std::string("VNOTEE1\0", 8));
    ASSERT_EQ(read_file_content(target).find("PRIVATE_TRANSFER_BODY"), std::string::npos);
    ASSERT_EQ(read_file_content(target + ".vswp").substr(0, 8), std::string("VNOTEE1\0", 8));
    const auto stored_config = nlohmann::json::parse(
        read_file_content(destination_path + "/vx_notebook/contents/" + folder + "/vx.json"));
    ASSERT_EQ(stored_config["files"][0]["attachments"], nlohmann::json::array({"spec.pdf"}));
    EncryptionTestString transferred, attachments_list, attachment_folder;
    ASSERT_EQ(vxcore_buffer_open_by_node_id(context, id.c_str(), &transferred.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, transferred.value, &data, &size), VXCORE_OK);
    ASSERT_EQ(std::string(static_cast<const char *>(data), size), body_for(id));
    ASSERT_EQ(
        vxcore_buffer_get_attachments_folder(context, transferred.value, &attachment_folder.value),
        VXCORE_OK);
    ASSERT_EQ(utf8_to_fs_path(attachment_folder.value).lexically_normal(),
              utf8_to_fs_path(target_assets).lexically_normal());
    ASSERT_EQ(vxcore_buffer_list_attachments(context, transferred.value, &attachments_list.value),
              VXCORE_OK);
    ASSERT(nlohmann::json::parse(attachments_list.value) == nlohmann::json::array({"spec.pdf"}));
    EncryptionResourceCapture capture;
    ASSERT_EQ(vxcore_buffer_read_resource(context, transferred.value,
                                          (folder + "/vx_assets/" + id + "/image.png").c_str(),
                                          capture_encryption_resource, &capture),
              VXCORE_OK);
    ASSERT_EQ(capture.bytes, image);
    ASSERT_EQ(vxcore_buffer_recover_backup(context, transferred.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_get_content_raw(context, transferred.value, &data, &size), VXCORE_OK);
    ASSERT_EQ(std::string(static_cast<const char *>(data), size),
              body_for(id) + "Unsaved backup\r\n");
    ASSERT_FALSE(path_exists(target + ".vswp"));
    ASSERT_EQ(vxcore_buffer_close(context, transferred.value), VXCORE_OK);
    ASSERT(encryption_file_tree(target_assets) == asset_tree);
    if (copy) {
      ASSERT_EQ(read_file_content(source_path), source_ciphertext);
      ASSERT_EQ(read_file_content(source_path + ".vswp"), source_backup);
      ASSERT(encryption_file_tree(assets.value) == asset_tree);
    } else {
      ASSERT_FALSE(path_exists(source_path));
      ASSERT_FALSE(path_exists(source_path + ".vswp"));
      ASSERT_FALSE(path_exists(assets.value));
    }
  }
  const auto moved_path = destination_path + "/Moved/source.md.vne";
  const auto moved_ciphertext = read_file_content(moved_path);
  ASSERT_EQ(vxcore_encryption_lock_all(context), VXCORE_OK);
  // Recycling moves ciphertext plus normal metadata/assets, without decrypting.
  ASSERT_EQ(vxcore_node_delete(context, destination_id.value, "Moved/source.md.vne"), VXCORE_OK);
  ASSERT_FALSE(path_exists(moved_path));
  ASSERT_FALSE(path_exists(destination_path + "/Moved/vx_assets/" + moved_id));
  EncryptionTestString recycle;
  ASSERT_EQ(vxcore_notebook_get_recycle_bin_path(context, destination_id.value, &recycle.value),
            VXCORE_OK);
  int recycled = 0;
  for (const auto &entry : std::filesystem::directory_iterator(utf8_to_fs_path(recycle.value))) {
    const auto recovered = entry.path() / "Moved";
    if (!std::filesystem::exists(recovered / "source.md.vne")) continue;
    ++recycled;
    ASSERT_EQ(read_file_content(fs_path_to_utf8(recovered / "source.md.vne")), moved_ciphertext);
    ASSERT(encryption_file_tree(fs_path_to_utf8(recovered / "vx_assets" / moved_id)) == asset_tree);
    const auto metadata_path = entry.path() / "vx_notebook" / "contents" / "Moved" / "vx.json";
    const auto metadata = nlohmann::json::parse(read_file_content(fs_path_to_utf8(metadata_path)));
    ASSERT_EQ(metadata["files"][0]["id"], moved_id);
    ASSERT(metadata["files"][0]["attachments"] == nlohmann::json::array({"spec.pdf"}));
  }
  ASSERT_EQ(recycled, 1);
  ASSERT_EQ(read_file_content(destination_path + "/Copied/vx_assets/" + copied_id + "/spec.pdf"),
            attachment);
  return 0;
}

namespace {

// Keep normal Git precedence enabled while excluding the developer's Git setup.
class LineEndingGitEnvironment {
 public:
  int Initialize(const std::filesystem::path &root) {
    const auto initialized = git_libgit2_init();
    if (initialized < 0) return initialized;
    initialized_ = true;
    config_path = fs_path_to_utf8(root / "git-config");
    std::error_code ec;
    std::filesystem::create_directories(utf8_to_fs_path(config_path), ec);
    if (ec) return -1;
    for (const auto level : {GIT_CONFIG_LEVEL_SYSTEM, GIT_CONFIG_LEVEL_GLOBAL, GIT_CONFIG_LEVEL_XDG,
                             GIT_CONFIG_LEVEL_PROGRAMDATA}) {
      git_buf path = GIT_BUF_INIT;
      const auto error = git_libgit2_opts(GIT_OPT_GET_SEARCH_PATH, level, &path);
      if (error == 0) search_paths_.emplace_back(level, path.ptr ? path.ptr : "");
      git_buf_dispose(&path);
      if (error != 0) return error;
      if (git_libgit2_opts(GIT_OPT_SET_SEARCH_PATH, level, config_path.c_str()) != 0) return -1;
    }
    for (const auto *name : {"HOME", "USERPROFILE", "XDG_CONFIG_HOME"}) {
      if (SetEnvironment(name, config_path.c_str()) != 0) return -1;
    }
    for (const auto *name :
         {"GIT_CONFIG_SYSTEM", "GIT_CONFIG_GLOBAL", "GIT_CONFIG_NOSYSTEM", "GIT_ATTR_NOSYSTEM",
          "GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_CEILING_DIRECTORIES",
          "GIT_CONFIG_COUNT", "GIT_CONFIG_PARAMETERS"}) {
      if (SetEnvironment(name, nullptr) != 0) return -1;
    }
    return 0;
  }

  ~LineEndingGitEnvironment() {
    for (auto it = environment_.rbegin(); it != environment_.rend(); ++it) {
#ifdef _WIN32
      _wputenv_s(it->name.c_str(), it->value.c_str());
#else
      if (it->present)
        setenv(it->name.c_str(), it->value.c_str(), 1);
      else
        unsetenv(it->name.c_str());
#endif
    }
    for (const auto &path : search_paths_) {
      git_libgit2_opts(GIT_OPT_SET_SEARCH_PATH, path.first, path.second.c_str());
    }
    if (initialized_) git_libgit2_shutdown();
  }

  std::string config_path;

 private:
  struct EnvironmentValue {
#ifdef _WIN32
    std::wstring name;
    std::wstring value;
#else
    std::string name;
    std::string value;
    bool present = false;
#endif
  };

  int SetEnvironment(const char *name, const char *value) {
#ifdef _WIN32
    const auto wide_name = utf8_to_fs_path(name).native();
    const auto *old = _wgetenv(wide_name.c_str());
    environment_.push_back({wide_name, old ? old : L""});
    const auto wide_value = value ? utf8_to_fs_path(value).native() : std::wstring();
    return _wputenv_s(wide_name.c_str(), wide_value.c_str());
#else
    const auto *old = std::getenv(name);
    environment_.push_back({name, old ? old : "", old != nullptr});
    return value ? setenv(name, value, 1) : unsetenv(name);
#endif
  }

  std::vector<EnvironmentValue> environment_;
  std::vector<std::pair<int, std::string>> search_paths_;
  bool initialized_ = false;
};

struct LineEndingFixture {
  BufferTestTempDirectory directory;
  LineEndingGitEnvironment git_environment;
  EncryptionTestContext context;
  std::string root;
  VxCoreError error = VXCORE_ERR_IO;

  LineEndingFixture() {
    if (!directory.valid()) return;
    if (git_environment.Initialize(directory.path()) != 0) return;
    root = fs_path_to_utf8(directory.path() / "files");
    std::error_code ec;
    std::filesystem::create_directory(utf8_to_fs_path(root), ec);
    if (ec) return;
    error = vxcore_context_create(nullptr, &context.value);
  }
};

int assert_line_ending(VxCoreContextHandle context, const char *buffer_id,
                       VxCoreLineEnding expected) {
  VxCoreLineEnding ending = VXCORE_LINE_ENDING_CR;
  const auto error = vxcore_buffer_get_line_ending_override(context, buffer_id, &ending);
  ASSERT_EQ(error, VXCORE_OK);
  ASSERT_EQ(ending, expected);
  return 0;
}

int read_line_ending_notebook_config(VxCoreContextHandle context, const char *notebook_id,
                                     nlohmann::json &config) {
  EncryptionTestString json;
  ASSERT_EQ(vxcore_notebook_get_config(context, notebook_id, &json.value), VXCORE_OK);
  ASSERT_NOT_NULL(json.value);
  config = nlohmann::json::parse(json.value, nullptr, false);
  ASSERT(config.is_object());
  return 0;
}

int stage_line_ending_attributes(git_repository *repository, const std::string &attributes) {
  git_index *raw_index = nullptr;
  ASSERT_EQ(git_repository_index(&raw_index, repository), 0);
  std::unique_ptr<git_index, decltype(&git_index_free)> index(raw_index, git_index_free);
  git_index_entry entry{};
  entry.mode = GIT_FILEMODE_BLOB;
  entry.path = ".gitattributes";
  ASSERT_EQ(git_index_add_from_buffer(index.get(), &entry, attributes.data(), attributes.size()),
            0);
  ASSERT_EQ(git_index_write(index.get()), 0);
  return 0;
}

void count_line_ending_config_event(const char *, const char *, void *userdata) {
  ++*static_cast<int *>(userdata);
}

// Always restore the real config, including when an assertion exits the test.
struct LineEndingConfigWriteBlocker {
  std::filesystem::path config;
  std::filesystem::path saved;
  bool moved = false;
  bool blocked = false;

  explicit LineEndingConfigWriteBlocker(const std::string &path)
      : config(utf8_to_fs_path(path)), saved(utf8_to_fs_path(path + ".saved")) {
    std::error_code ec;
    std::filesystem::rename(config, saved, ec);
    if (ec) return;
    moved = true;
    blocked = std::filesystem::create_directory(config, ec) && !ec;
  }

  ~LineEndingConfigWriteBlocker() {
    if (!moved) return;
    std::error_code ec;
    if (blocked) std::filesystem::remove(config, ec);
    std::filesystem::rename(saved, config, ec);
  }
};

}  // namespace

int test_buffer_line_ending_bundled_metadata() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestGitRepository repository;
  ASSERT_EQ(git_repository_init(&repository.value, fixture.root.c_str(), 0), 0);
  write_file(fixture.root + "/.gitattributes", "* text eol=crlf\n");
  const auto notebook_path = fixture.root + "/notebook";
  EncryptionTestString notebook, file, buffer;
  ASSERT_EQ(vxcore_notebook_create(
                context, notebook_path.c_str(),
                "{\"name\":\"Line endings\",\"metadata\":{\"future\":{\"nested\":[1,\"keep\"]}}}",
                VXCORE_NOTEBOOK_BUNDLED, &notebook.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook.value, ".", "note.md", &file.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, notebook.value, "note.md", &buffer.value), VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);

  nlohmann::json config;
  ASSERT_EQ(read_line_ending_notebook_config(context, notebook.value, config), 0);
  const auto unrelated = config["metadata"]["future"];
  const std::pair<nlohmann::json, VxCoreLineEnding> values[] = {
      {"lf", VXCORE_LINE_ENDING_LF},
      {"crlf", VXCORE_LINE_ENDING_CRLF},
      {"cr", VXCORE_LINE_ENDING_CR},
      {nullptr, VXCORE_LINE_ENDING_UNSPECIFIED},
      {true, VXCORE_LINE_ENDING_UNSPECIFIED},
      {1, VXCORE_LINE_ENDING_UNSPECIFIED},
      {nlohmann::json::array({"lf"}), VXCORE_LINE_ENDING_UNSPECIFIED},
      {nlohmann::json::object({{"style", "lf"}}), VXCORE_LINE_ENDING_UNSPECIFIED},
      {"", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"LF", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"platform", VXCORE_LINE_ENDING_UNSPECIFIED}};
  int revision = -1;
  ASSERT_EQ(vxcore_buffer_get_revision(context, buffer.value, &revision), VXCORE_OK);
  for (const auto &value : values) {
    config["metadata"]["lineEnding"] = value.first;
    ASSERT_EQ(vxcore_notebook_update_config(context, notebook.value, config.dump().c_str()),
              VXCORE_OK);
    const auto before = snapshot_attachment_test_tree(fixture.root);
    ASSERT_EQ(assert_line_ending(context, buffer.value, value.second), 0);
    ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
    int current_revision = -1;
    ASSERT_EQ(vxcore_buffer_get_revision(context, buffer.value, &current_revision), VXCORE_OK);
    ASSERT_EQ(current_revision, revision);
  }

  config["metadata"]["lineEnding"] = "crlf";
  ASSERT_EQ(vxcore_notebook_update_config(context, notebook.value, config.dump().c_str()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(context, notebook.value), VXCORE_OK);
  EncryptionTestString reopened, reopened_buffer;
  ASSERT_EQ(vxcore_notebook_open(context, notebook_path.c_str(), &reopened.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, reopened.value, "note.md", &reopened_buffer.value),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, reopened_buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  ASSERT_EQ(read_line_ending_notebook_config(context, reopened.value, config), 0);
  ASSERT(config["metadata"]["future"] == unrelated);
  ASSERT_EQ(config["metadata"]["lineEnding"], "crlf");

  config["metadata"].erase("lineEnding");
  ASSERT_EQ(vxcore_notebook_update_config(context, reopened.value, config.dump().c_str()),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, reopened_buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT_EQ(vxcore_buffer_close(context, reopened_buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(context, reopened.value), VXCORE_OK);
  EncryptionTestString inherited, inherited_buffer;
  ASSERT_EQ(vxcore_notebook_open(context, notebook_path.c_str(), &inherited.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, inherited.value, "note.md", &inherited_buffer.value),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, inherited_buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT_EQ(read_line_ending_notebook_config(context, inherited.value, config), 0);
  ASSERT_FALSE(config["metadata"].contains("lineEnding"));
  ASSERT(config["metadata"]["future"] == unrelated);
  return 0;
}

int test_buffer_line_ending_config_publication() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestString notebook, file, buffer;
  ASSERT_EQ(vxcore_notebook_create(
                context, fixture.root.c_str(),
                "{\"name\":\"Publication\",\"metadata\":{\"lineEnding\":\"lf\",\"keep\":42}}",
                VXCORE_NOTEBOOK_BUNDLED, &notebook.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_file_create(context, notebook.value, ".", "note.md", &file.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, notebook.value, "note.md", &buffer.value), VXCORE_OK);
  int events = 0;
  ASSERT_EQ(
      vxcore_on_event(context, "notebook.config_changed", count_line_ending_config_event, &events),
      VXCORE_OK);
  nlohmann::json config;
  ASSERT_EQ(read_line_ending_notebook_config(context, notebook.value, config), 0);
  config["metadata"]["lineEnding"] = "crlf";
  ASSERT_EQ(vxcore_notebook_update_config(context, notebook.value, config.dump().c_str()),
            VXCORE_OK);
  ASSERT_EQ(events, 1);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  const auto config_path = fixture.root + "/vx_notebook/config.json";
  const auto original_bytes = read_file_content(config_path);
  auto rejected = config;
  rejected["metadata"]["lineEnding"] = "cr";
  rejected["name"] = "Rejected publication";
  {
    LineEndingConfigWriteBlocker blocker(config_path);
    ASSERT_TRUE(blocker.blocked);
    const auto before = snapshot_attachment_test_tree(fixture.root);
    const auto error =
        vxcore_notebook_update_config(context, notebook.value, rejected.dump().c_str());
    ASSERT_NE(error, VXCORE_OK);
    ASSERT_EQ(events, 1);
    ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
    nlohmann::json after;
    ASSERT_EQ(read_line_ending_notebook_config(context, notebook.value, after), 0);
    ASSERT(after == config);
    ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  }
  ASSERT_EQ(read_file_content(config_path), original_bytes);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook.value, true), VXCORE_OK);
  const auto read_only_events = events;
  const auto before = snapshot_attachment_test_tree(fixture.root);
  ASSERT_EQ(vxcore_notebook_update_config(context, notebook.value, rejected.dump().c_str()),
            VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(events, read_only_events);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  ASSERT_EQ(vxcore_notebook_set_read_only(context, notebook.value, false), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(context, buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_notebook_close(context, notebook.value), VXCORE_OK);
  EncryptionTestString reopened, reopened_buffer;
  ASSERT_EQ(vxcore_notebook_open(context, fixture.root.c_str(), &reopened.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, reopened.value, "note.md", &reopened_buffer.value),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, reopened_buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  ASSERT_EQ(vxcore_off_event(context, "notebook.config_changed", count_line_ending_config_event),
            VXCORE_OK);
  return 0;
}

int test_buffer_line_ending_git_precedence() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestGitRepository repository;
  ASSERT_EQ(git_repository_init(&repository.value, fixture.root.c_str(), 0), 0);
  write_file(fixture.root + "/.gitattributes", "* text=auto eol=lf\r\n");
  const auto raw_path = fixture.root + "/raw";
  const auto nested_path = raw_path + "/nested";
  create_directory(nested_path);
  write_file(nested_path + "/.gitattributes",
             "*.md eol=crlf\r\n"
             "last.md eol=crlf\r\nlast.md eol=lf\r\n"
             "inherit.md !eol\r\nnottext.md -text\r\nbinary.md binary\r\n"
             "boolean.md eol\r\nfalse.md -eol\r\ninvalid.md eol=cr\r\nupper.md eol=LF\r\n"
             "textonly.md !eol text\r\nautoonly.md !eol text=auto\r\nlegacy.md !eol crlf\r\n"
             "unspecified-text.md !text eol=crlf\r\n");
  EncryptionTestString notebook, root_buffer, raw_buffer;
  ASSERT_EQ(
      vxcore_notebook_create(context, raw_path.c_str(),
                             "{\"name\":\"Raw inside Git\",\"metadata\":{\"lineEnding\":\"cr\"}}",
                             VXCORE_NOTEBOOK_RAW, &notebook.value),
      VXCORE_OK);
  write_file(fixture.root + "/outside.md", "external\n");
  write_file(raw_path + "/root.md", "raw\n");
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, (fixture.root + "/outside.md").c_str(),
                               &root_buffer.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, notebook.value, "root.md", &raw_buffer.value), VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, root_buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT_EQ(assert_line_ending(context, raw_buffer.value, VXCORE_LINE_ENDING_LF), 0);
  const std::pair<const char *, VxCoreLineEnding> cases[] = {
      {u8"caf\u00e9 note.md", VXCORE_LINE_ENDING_CRLF},
      {"last.md", VXCORE_LINE_ENDING_LF},
      {"inherit.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"nottext.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"binary.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"boolean.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"false.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"invalid.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"upper.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"textonly.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"autoonly.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"legacy.md", VXCORE_LINE_ENDING_UNSPECIFIED},
      {"unspecified-text.md", VXCORE_LINE_ENDING_CRLF}};
  for (const auto &entry : cases) {
    const auto relative = std::string("nested/") + entry.first;
    write_file(raw_path + "/" + relative, "content\r\n");
    EncryptionTestString buffer;
    ASSERT_EQ(vxcore_buffer_open(context, notebook.value, relative.c_str(), &buffer.value),
              VXCORE_OK);
    const auto before = snapshot_attachment_test_tree(fixture.root);
    ASSERT_EQ(assert_line_ending(context, buffer.value, entry.second), 0);
    ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  }
  // text=auto does not authorize loading the body or guessing whether it is binary.
  write_file(nested_path + "/opaque.md", std::string("A\0B\n", 4));
  EncryptionTestString opaque;
  ASSERT_EQ(vxcore_buffer_open(context, notebook.value, "nested/opaque.md", &opaque.value),
            VXCORE_OK);
  int revision = -1;
  ASSERT_EQ(vxcore_buffer_get_revision(context, opaque.value, &revision), VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, opaque.value, VXCORE_LINE_ENDING_CRLF), 0);
  int after_revision = -1;
  ASSERT_EQ(vxcore_buffer_get_revision(context, opaque.value, &after_revision), VXCORE_OK);
  ASSERT_EQ(after_revision, revision);
  return 0;
}

int test_buffer_line_ending_git_refresh_and_index() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestGitRepository repository;
  ASSERT_EQ(git_repository_init(&repository.value, fixture.root.c_str(), 0), 0);
  const auto attributes = fixture.root + "/.gitattributes";
  const auto note = fixture.root + "/note.md";
  write_file(note, "body\n");
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, note.c_str(), &buffer.value), VXCORE_OK);
  const auto before = snapshot_attachment_test_tree(fixture.root);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  ASSERT_FALSE(path_exists(fixture.root + "/.git/index"));
  write_file(attributes, "* text eol=crlf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  write_file(attributes, "* text eol=lf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(attributes)));
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);

  ASSERT_EQ(stage_line_ending_attributes(repository.value, "* text eol=lf\n"), 0);
  write_file(attributes, "* text eol=crlf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  // Explicitly clear the indexed rule in the higher-precedence working-tree file.
  write_file(attributes, "* !eol\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(attributes)));
  const auto indexed_before = snapshot_attachment_test_tree(fixture.root);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == indexed_before);
  const auto info = fixture.root + "/.git/info/attributes";
  write_file(info, "* eol=crlf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  write_file(info, "* -text\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(info)));
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  git_index *raw_index = nullptr;
  ASSERT_EQ(git_repository_index(&raw_index, repository.value), 0);
  std::unique_ptr<git_index, decltype(&git_index_free)> index(raw_index, git_index_free);
  ASSERT_EQ(git_index_read(index.get(), 1), 0);
  ASSERT_EQ(git_index_remove_bypath(index.get(), ".gitattributes"), 0);
  ASSERT_EQ(git_index_write(index.get()), 0);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  return 0;
}

int test_buffer_line_ending_git_global_and_system() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto config_dir = fixture.git_environment.config_path;
  const auto system_attributes = config_dir + "/gitattributes";
  const auto global_attributes = config_dir + "/custom-attributes";
  const auto global_config_path = config_dir + "/.gitconfig";
  write_file(system_attributes, "* text eol=lf\n");
  write_file(global_attributes, "* text eol=crlf\n");
  write_file(global_config_path, "");
  {
    git_config *raw_config = nullptr;
    ASSERT_EQ(git_config_open_ondisk(&raw_config, global_config_path.c_str()), 0);
    std::unique_ptr<git_config, decltype(&git_config_free)> config(raw_config, git_config_free);
    ASSERT_EQ(git_config_set_string(config.get(), "core.attributesfile",
                                    normalize_path(global_attributes).c_str()),
              0);
  }
  EncryptionTestGitRepository repository;
  ASSERT_EQ(git_repository_init(&repository.value, fixture.root.c_str(), 0), 0);
  write_file(fixture.root + "/note.md", "body\n");
  EncryptionTestString buffer;
  ASSERT_EQ(
      vxcore_buffer_open(context, nullptr, (fixture.root + "/note.md").c_str(), &buffer.value),
      VXCORE_OK);
  const auto before = snapshot_attachment_test_tree(fixture.root);
  const auto config_before = snapshot_attachment_test_tree(config_dir);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  ASSERT(snapshot_attachment_test_tree(config_dir) == config_before);
  write_file(global_attributes, "");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  write_file(global_attributes, "* text eol=crlf\n");
  const auto attributes = fixture.root + "/.gitattributes";
  write_file(attributes, "* text eol=lf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  write_file(fixture.root + "/.git/info/attributes", "* eol=crlf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(fixture.root + "/.git/info/attributes")));
  ASSERT(std::filesystem::remove(utf8_to_fs_path(attributes)));
  ASSERT(std::filesystem::remove(utf8_to_fs_path(global_config_path)));
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(system_attributes)));
  // Git's conversion defaults are not an eol attribute and cannot override editor policy.
  git_config *raw_config = nullptr;
  ASSERT_EQ(git_repository_config(&raw_config, repository.value), 0);
  std::unique_ptr<git_config, decltype(&git_config_free)> config(raw_config, git_config_free);
  ASSERT_EQ(git_config_set_bool(config.get(), "core.autocrlf", 1), 0);
  ASSERT_EQ(git_config_set_string(config.get(), "core.eol", "crlf"), 0);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  return 0;
}

int test_buffer_line_ending_git_nearest_root() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestGitRepository outer, nested;
  ASSERT_EQ(git_repository_init(&outer.value, fixture.root.c_str(), 0), 0);
  write_file(fixture.root + "/.gitattributes", "* text eol=crlf\n");
  const auto nested_path = fixture.root + "/nested";
  create_directory(nested_path);
  write_file(nested_path + "/note.md", "body\n");
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, (nested_path + "/note.md").c_str(), &buffer.value),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_CRLF), 0);
  ASSERT_EQ(git_repository_init(&nested.value, nested_path.c_str(), 0), 0);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  write_file(nested_path + "/.gitattributes", "* text eol=lf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(nested_path + "/.gitattributes")));
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);

  const auto invalid_path = fixture.root + "/invalid";
  create_directory(invalid_path);
  write_file(invalid_path + "/note.md", "body\n");
  EncryptionTestString invalid;
  ASSERT_EQ(
      vxcore_buffer_open(context, nullptr, (invalid_path + "/note.md").c_str(), &invalid.value),
      VXCORE_OK);
  for (const auto *marker : {"not a gitfile\n", "gitdir: missing-target\n"}) {
    write_file(invalid_path + "/.git", marker);
    const auto before = snapshot_attachment_test_tree(fixture.root);
    VxCoreLineEnding ending = VXCORE_LINE_ENDING_CRLF;
    const auto error = vxcore_buffer_get_line_ending_override(context, invalid.value, &ending);
    ASSERT_NE(error, VXCORE_OK);
    ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);
    ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  }
  ASSERT(std::filesystem::remove(utf8_to_fs_path(invalid_path + "/.git")));
  create_directory(invalid_path + "/.git");
  VxCoreLineEnding ending = VXCORE_LINE_ENDING_CRLF;
  const auto error = vxcore_buffer_get_line_ending_override(context, invalid.value, &ending);
  ASSERT_NE(error, VXCORE_OK);
  ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);
  ASSERT(std::filesystem::remove(utf8_to_fs_path(invalid_path + "/.git")));
  EncryptionTestDirectoryLink dangling;
  dangling.path = invalid_path + "/.git";
  ASSERT_TRUE(vxcore_test::create_junction(fixture.root + "/missing-git-directory", dangling.path));
  ending = VXCORE_LINE_ENDING_CRLF;
  const auto dangling_error =
      vxcore_buffer_get_line_ending_override(context, invalid.value, &ending);
  ASSERT_NE(dangling_error, VXCORE_OK);
  ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);
  return 0;
}

int test_buffer_line_ending_gitfile_and_alias() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestGitRepository outer, repository;
  ASSERT_EQ(git_repository_init(&outer.value, fixture.root.c_str(), 0), 0);
  write_file(fixture.root + "/.gitattributes", "* text eol=crlf\n");
  const auto workdir = fixture.root + "/worktree";
  const auto gitdir = fs_path_to_utf8(fixture.directory.path() / "separate.git");
  create_directory(workdir);
  git_repository_init_options options = GIT_REPOSITORY_INIT_OPTIONS_INIT;
  options.flags = GIT_REPOSITORY_INIT_MKPATH | GIT_REPOSITORY_INIT_RELATIVE_GITLINK;
  options.workdir_path = workdir.c_str();
  ASSERT_EQ(git_repository_init_ext(&repository.value, gitdir.c_str(), &options), 0);
  ASSERT(std::filesystem::is_regular_file(utf8_to_fs_path(workdir + "/.git")));
  write_file(workdir + "/.gitattributes", "* text eol=lf\n");
  write_file(workdir + "/note.md", "body\n");
  EncryptionTestString buffer;
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, (workdir + "/note.md").c_str(), &buffer.value),
            VXCORE_OK);
  const auto before = snapshot_attachment_test_tree(fixture.root);
  const auto git_before = snapshot_attachment_test_tree(gitdir);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  ASSERT(snapshot_attachment_test_tree(gitdir) == git_before);
  // A now-missing body still resolves its parent's repository, without loading it.
  ASSERT(std::filesystem::remove(utf8_to_fs_path(workdir + "/note.md")));
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  write_file(workdir + "/note.md", "body\n");

  const auto misplaced = fixture.root + "/misplaced";
  create_directory(misplaced);
  write_file(misplaced + "/.git",
             "gitdir: " + normalize_path(git_repository_path(repository.value)) + "\n");
  write_file(misplaced + "/note.md", "body\n");
  EncryptionTestString outside_workdir;
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, (misplaced + "/note.md").c_str(),
                               &outside_workdir.value),
            VXCORE_OK);
  VxCoreLineEnding ending = VXCORE_LINE_ENDING_CRLF;
  ASSERT_EQ(vxcore_buffer_get_line_ending_override(context, outside_workdir.value, &ending),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);

  create_directory(workdir + "/subdirectory");
  write_file(workdir + "/subdirectory/note.md", "body\n");
  EncryptionTestDirectoryLink link;
  link.path = fixture.root + "/alias";
  ASSERT_TRUE(vxcore_test::create_junction(workdir + "/subdirectory", link.path));
  EncryptionTestString alias_buffer;
  ASSERT_EQ(
      vxcore_buffer_open(context, nullptr, (link.path + "/note.md").c_str(), &alias_buffer.value),
      VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, alias_buffer.value, VXCORE_LINE_ENDING_LF), 0);
  return 0;
}

int test_buffer_line_ending_query_contract() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto note = fixture.root + "/note.md";
  write_file(note, "body\n");
  EncryptionTestString buffer, virtual_buffer;
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, note.c_str(), &buffer.value), VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  write_file(fixture.root + "/.gitattributes", "* text eol=crlf\n");
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  const auto raw_path = fixture.root + "/raw";
  create_directory(raw_path);
  write_file(raw_path + "/note.md", "body\n");
  EncryptionTestString raw_notebook, raw_buffer;
  ASSERT_EQ(
      vxcore_notebook_create(context, raw_path.c_str(),
                             "{\"name\":\"Raw without Git\",\"metadata\":{\"lineEnding\":\"lf\"}}",
                             VXCORE_NOTEBOOK_RAW, &raw_notebook.value),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open(context, raw_notebook.value, "note.md", &raw_buffer.value),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, raw_buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT_EQ(vxcore_buffer_open_virtual(context, "vx://line-ending-test", &virtual_buffer.value),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, virtual_buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  VxCoreLineEnding ending = VXCORE_LINE_ENDING_CR;
  ASSERT_EQ(vxcore_buffer_get_line_ending_override(nullptr, buffer.value, &ending),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);
  ending = VXCORE_LINE_ENDING_CR;
  ASSERT_EQ(vxcore_buffer_get_line_ending_override(context, nullptr, &ending),
            VXCORE_ERR_NULL_POINTER);
  ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);
  ASSERT_EQ(vxcore_buffer_get_line_ending_override(context, buffer.value, nullptr),
            VXCORE_ERR_NULL_POINTER);
  ending = VXCORE_LINE_ENDING_CR;
  ASSERT_EQ(vxcore_buffer_get_line_ending_override(context, "unknown-buffer-id", &ending),
            VXCORE_ERR_BUFFER_NOT_FOUND);
  ASSERT_EQ(ending, VXCORE_LINE_ENDING_UNSPECIFIED);
  // A bare repository has no .git marker and must not consume attributes.
  EncryptionTestGitRepository bare;
  const auto bare_path = fixture.root + "/bare.git";
  create_directory(bare_path);
  ASSERT_EQ(git_repository_init(&bare.value, bare_path.c_str(), 1), 0);
  write_file(bare_path + "/.gitattributes", "* text eol=crlf\n");
  write_file(bare_path + "/note.md", "body\n");
  EncryptionTestString bare_buffer;
  ASSERT_EQ(
      vxcore_buffer_open(context, nullptr, (bare_path + "/note.md").c_str(), &bare_buffer.value),
      VXCORE_OK);
  const auto before = snapshot_attachment_test_tree(fixture.root);
  ASSERT_EQ(assert_line_ending(context, bare_buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  return 0;
}

int test_buffer_line_ending_encrypted_notebook() {
  LineEndingFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  EncryptionTestGitRepository repository;
  ASSERT_EQ(git_repository_init(&repository.value, fixture.root.c_str(), 0), 0);
  write_file(fixture.root + "/.gitattributes", "* text eol=crlf\n");
  EncryptionTestString notebook, note, buffer;
  const auto notebook_path = fixture.root + "/protected";
  ASSERT_EQ(vxcore_notebook_create(
                context, notebook_path.c_str(),
                "{\"name\":\"Protected endings\",\"metadata\":{\"lineEnding\":\"lf\"}}",
                VXCORE_NOTEBOOK_BUNDLED, &notebook.value),
            VXCORE_OK);
  ASSERT_EQ(initialize_test_encryption(context, notebook.value), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook.value, "", "note.md", "markdown", "", 0,
                                          &note.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, note.value, &buffer.value), VXCORE_OK);
  // Open protected buffers retain a key lease; querying policy must not rewrite the envelope.
  const auto before = snapshot_attachment_test_tree(fixture.root);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_LF), 0);
  ASSERT(snapshot_attachment_test_tree(fixture.root) == before);
  nlohmann::json config;
  ASSERT_EQ(read_line_ending_notebook_config(context, notebook.value, config), 0);
  config["metadata"].erase("lineEnding");
  ASSERT_EQ(vxcore_notebook_update_config(context, notebook.value, config.dump().c_str()),
            VXCORE_OK);
  ASSERT_EQ(assert_line_ending(context, buffer.value, VXCORE_LINE_ENDING_UNSPECIFIED), 0);
  return 0;
}

int test_reconfiguration_refuses_unregistered_index_conflicts() {
  struct Scope {
    VxCoreContextHandle context = nullptr;
    char *notebook = nullptr;
    git_repository *repository = nullptr;
    git_index *index = nullptr;
    std::string root = get_test_path("sync_unregistered_index_conflict");
    ~Scope() {
      git_index_free(index);
      git_repository_free(repository);
      if (context && notebook) vxcore_notebook_close(context, notebook);
      vxcore_string_free(notebook);
      if (context) vxcore_context_destroy(context);
      cleanup_test_dir(root);
    }
  } scope;
  cleanup_test_dir(scope.root);
  ASSERT_EQ(vxcore_context_create(nullptr, &scope.context), VXCORE_OK);
  ASSERT_EQ(
      vxcore_notebook_create(scope.context, scope.root.c_str(), "{\"name\":\"Retirement guard\"}",
                             VXCORE_NOTEBOOK_BUNDLED, &scope.notebook),
      VXCORE_OK);
  const auto gitdir = std::filesystem::u8path(scope.root) / "vx_notebook/vx_sync";
  std::filesystem::create_directories(gitdir);
  git_repository_init_options options = GIT_REPOSITORY_INIT_OPTIONS_INIT;
  options.flags = GIT_REPOSITORY_INIT_MKPATH | GIT_REPOSITORY_INIT_NO_DOTGIT_DIR;
  options.workdir_path = scope.root.c_str();
  options.initial_head = "main";
  ASSERT_EQ(git_repository_init_ext(&scope.repository, gitdir.u8string().c_str(), &options), 0);
  ASSERT_EQ(git_repository_index(&scope.index, scope.repository), 0);
  git_index_entry ancestor = {};
  ancestor.mode = GIT_FILEMODE_BLOB;
  ancestor.path = "ordinary.md";
  ASSERT_EQ(git_blob_create_frombuffer(&ancestor.id, scope.repository, "base", 4), 0);
  auto ours = ancestor;
  auto theirs = ancestor;
  ASSERT_EQ(git_blob_create_frombuffer(&ours.id, scope.repository, "ours", 4), 0);
  ASSERT_EQ(git_blob_create_frombuffer(&theirs.id, scope.repository, "theirs", 6), 0);
  ASSERT_EQ(git_index_conflict_add(scope.index, &ancestor, &ours, &theirs), 0);
  ASSERT_EQ(git_index_write(scope.index), 0);
  ASSERT_EQ(git_repository_state(scope.repository), GIT_REPOSITORY_STATE_NONE);
  ASSERT_EQ(vxcore_sync_check_reconfiguration(scope.context, scope.notebook),
            VXCORE_ERR_SYNC_CONFLICT);
  int registered = 1;
  ASSERT_EQ(vxcore_sync_is_registered(scope.context, scope.notebook, &registered), VXCORE_OK);
  ASSERT_EQ(registered, 0);
  git_index_conflict_cleanup(scope.index);
  ASSERT_EQ(git_index_write(scope.index), 0);
  ASSERT_EQ(vxcore_sync_check_reconfiguration(scope.context, scope.notebook), VXCORE_OK);
  return 0;
}

namespace {
const char *const kMemoryOptions = R"({"displayName":"Memory document","editorType":"text"})";

struct MemorySourceState {
  std::string persisted;
  std::vector<std::string> writes;
  int loads = 0;
  int destroys = 0;
  VxCoreError load_error = VXCORE_OK;
  VxCoreError save_error = VXCORE_OK;
  bool throw_load = false;
  bool throw_save = false;
  bool throw_destroy = false;
  bool invalid_sink = false;
  bool empty_without_sink = false;
  std::mutex mutex;
  std::condition_variable condition;
  bool block_save = false;
  bool save_entered = false;
  bool release_save = false;

  static VxCoreError Load(void *userdata, VxCoreBufferContentSink sink, void *sink_userdata) {
    auto &source = *static_cast<MemorySourceState *>(userdata);
    ++source.loads;
    if (source.throw_load) throw 42;
    if (source.invalid_sink) {
      sink(sink_userdata, nullptr, 1);  // Deliberately ignore error; core must retain it.
      sink(sink_userdata, "discard", 7);
      return VXCORE_OK;
    }
    if (source.empty_without_sink) return source.load_error;
    auto error = sink(sink_userdata, nullptr, 0);
    if (error != VXCORE_OK) return error;
    const auto split = source.persisted.size() / 2;
    error = sink(sink_userdata, source.persisted.data(), split);
    if (error != VXCORE_OK) return error;
    error = sink(sink_userdata, source.persisted.data() + split, source.persisted.size() - split);
    return error == VXCORE_OK ? source.load_error : error;
  }

  static VxCoreError Save(void *userdata, const void *data, size_t size) {
    auto &source = *static_cast<MemorySourceState *>(userdata);
    {
      std::unique_lock<std::mutex> lock(source.mutex);
      source.save_entered = true;
      source.condition.notify_all();
      if (source.block_save) source.condition.wait(lock, [&]() { return source.release_save; });
    }
    source.writes.emplace_back(size ? std::string(static_cast<const char *>(data), size) : "");
    if (source.throw_save) throw 42;
    if (source.save_error != VXCORE_OK) return source.save_error;
    source.persisted = source.writes.back();
    return VXCORE_OK;
  }

  static void Destroy(void *userdata) {
    auto &source = *static_cast<MemorySourceState *>(userdata);
    ++source.destroys;
    if (source.throw_destroy) throw 42;
  }

  VxCoreBufferContentCallbacks Callbacks(bool load = true, bool save = true) {
    return {this, load ? Load : nullptr, save ? Save : nullptr, Destroy};
  }
};

struct MemorySaveHandle {
  VxCoreBufferSaveHandle value = nullptr;
  ~MemorySaveHandle() { vxcore_buffer_save_free(value); }
};

struct MemorySaveWorker {
  MemorySourceState &source;
  VxCoreError result = VXCORE_ERR_UNKNOWN;
  std::thread thread;
  MemorySaveWorker(MemorySourceState &state, VxCoreBufferSaveHandle handle)
      : source(state), thread([this, handle]() { result = vxcore_buffer_execute_save(handle); }) {}
  bool WaitStarted() {
    std::unique_lock<std::mutex> lock(source.mutex);
    return source.condition.wait_for(lock, std::chrono::seconds(5),
                                     [&]() { return source.save_entered; });
  }
  void Finish() {
    {
      std::lock_guard<std::mutex> lock(source.mutex);
      source.release_save = true;
      source.condition.notify_all();
    }
    if (thread.joinable()) thread.join();
  }
  ~MemorySaveWorker() { Finish(); }
};

nlohmann::json memory_buffer_facts(VxCoreContextHandle context, const char *id) {
  EncryptionTestString json;
  if (vxcore_buffer_get(context, id, &json.value) != VXCORE_OK) return nullptr;
  return nlohmann::json::parse(json.value);
}

int assert_memory_body(VxCoreContextHandle context, const char *id, const std::string &expected,
                       int revision, bool modified) {
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, id, &data, &size), VXCORE_OK);
  ASSERT_EQ(size, expected.size());
  ASSERT_EQ(size ? std::string(static_cast<const char *>(data), size) : "", expected);
  const auto facts = memory_buffer_facts(context, id);
  ASSERT_EQ(facts.at("revision").get<int>(), revision);
  ASSERT_EQ(facts.at("modified").get<bool>(), modified);
  return 0;
}
}  // namespace

int test_memory_buffer_body_and_failures() {
  MemorySourceState source;
  source.persisted = std::string("A\0\xff\r\nB", 6);
  EncryptionTestContext context;
  ASSERT_EQ(vxcore_context_create(nullptr, &context.value), VXCORE_OK);
  const auto callbacks = source.Callbacks();
  EncryptionTestString id;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://binary.vne", kMemoryOptions, "ignored",
                                      7, &callbacks, &id.value),
            VXCORE_OK);
  ASSERT_EQ(source.loads, 1);
  ASSERT_EQ(assert_memory_body(context.value, id.value, source.persisted, 0, false), 0);
  const auto facts = memory_buffer_facts(context.value, id.value);
  ASSERT_TRUE(facts.at("isMemoryBacked").get<bool>());
  ASSERT_TRUE(facts.at("isVirtual").get<bool>());
  ASSERT_TRUE(facts.at("canSave").get<bool>());
  ASSERT_TRUE(facts.at("canReload").get<bool>());
  ASSERT_EQ(facts.at("editorType"), "text");
  ASSERT_EQ(facts.at("displayName"), "Memory document");
  ASSERT_FALSE(facts.value("encrypted", false));

  const std::string changed("new\0body", 8);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context.value, id.value, changed.data(), changed.size()),
            VXCORE_OK);
  source.load_error = VXCORE_ERR_IO;
  ASSERT_EQ(vxcore_buffer_reload(context.value, id.value), VXCORE_ERR_IO);
  ASSERT_EQ(assert_memory_body(context.value, id.value, changed, 1, true), 0);
  source.load_error = VXCORE_OK;
  source.invalid_sink = true;
  ASSERT_EQ(vxcore_buffer_reload(context.value, id.value), VXCORE_ERR_NULL_POINTER);
  ASSERT_EQ(assert_memory_body(context.value, id.value, changed, 1, true), 0);
  source.invalid_sink = false;
  source.throw_load = true;
  ASSERT_EQ(vxcore_buffer_reload(context.value, id.value), VXCORE_ERR_UNKNOWN);
  ASSERT_EQ(assert_memory_body(context.value, id.value, changed, 1, true), 0);
  source.throw_load = false;
  const auto original = source.persisted;
  source.save_error = VXCORE_ERR_IO;
  ASSERT_EQ(vxcore_buffer_save(context.value, id.value), VXCORE_ERR_IO);
  ASSERT_EQ(assert_memory_body(context.value, id.value, changed, 1, true), 0);
  ASSERT_EQ(source.persisted, original);
  ASSERT_EQ(memory_buffer_facts(context.value, id.value).at("state"), VXCORE_BUFFER_SAVE_FAILED);
  source.save_error = VXCORE_OK;
  source.throw_save = true;
  ASSERT_EQ(vxcore_buffer_save(context.value, id.value), VXCORE_ERR_UNKNOWN);
  ASSERT_EQ(assert_memory_body(context.value, id.value, changed, 1, true), 0);
  source.throw_save = false;
  ASSERT_EQ(vxcore_buffer_save(context.value, id.value), VXCORE_OK);
  ASSERT_EQ(source.persisted, changed);
  ASSERT_EQ(assert_memory_body(context.value, id.value, changed, 1, false), 0);
  source.empty_without_sink = true;
  ASSERT_EQ(vxcore_buffer_reload(context.value, id.value), VXCORE_OK);
  ASSERT_EQ(assert_memory_body(context.value, id.value, "", 2, false), 0);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context.value, id.value, nullptr, 0), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context.value, id.value), VXCORE_OK);
  ASSERT_TRUE(source.persisted.empty());
  source.throw_destroy = true;
  ASSERT_EQ(vxcore_buffer_close(context.value, id.value), VXCORE_OK);
  ASSERT_EQ(source.destroys, 1);
  return 0;
}

int test_memory_buffer_scratch_read_only_and_resources() {
  BufferTestTempDirectory directory;
  ASSERT_TRUE(directory.valid());
  MemorySourceState source;
  source.persisted = "read only";
  EncryptionTestContext context;
  ASSERT_EQ(vxcore_context_create(nullptr, &context.value), VXCORE_OK);
  EncryptionTestString scratch, readonly, save_only, output, resource_base;
  const std::string binary("VNOTEE1\0raw bytes", 16);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://scratch", kMemoryOptions, binary.data(),
                                      binary.size(), nullptr, &scratch.value),
            VXCORE_OK);
  ASSERT_EQ(assert_memory_body(context.value, scratch.value, binary, 0, false), 0);
  ASSERT_FALSE(memory_buffer_facts(context.value, scratch.value).at("canSave").get<bool>());
  ASSERT_FALSE(memory_buffer_facts(context.value, scratch.value).at("canReload").get<bool>());
  ASSERT_EQ(vxcore_buffer_save(context.value, scratch.value), VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_buffer_reload(context.value, scratch.value), VXCORE_ERR_UNSUPPORTED);
  MemorySaveHandle snapshot;
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, scratch.value, &snapshot.value),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(snapshot.value);
  ASSERT_EQ(vxcore_buffer_write_backup(context.value, scratch.value), VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_buffer_recover_backup(context.value, scratch.value), VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_buffer_discard_backup(context.value, scratch.value), VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_buffer_get_backup_path(context.value, scratch.value, &output.value),
            VXCORE_ERR_UNSUPPORTED);
  int has_backup = 1;
  ASSERT_EQ(vxcore_buffer_has_backup(context.value, scratch.value, &has_backup), VXCORE_OK);
  ASSERT_EQ(has_backup, 0);
  ASSERT_EQ(vxcore_buffer_get_resource_base_path(context.value, scratch.value, &output.value),
            VXCORE_ERR_UNSUPPORTED);
  EncryptionResourceCapture capture;
  ASSERT_EQ(vxcore_buffer_read_resource(context.value, scratch.value, "CMakeLists.txt",
                                        capture_encryption_resource, &capture),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(capture.calls, 0);
  ASSERT_EQ(vxcore_buffer_check_external_changes(context.value, scratch.value), VXCORE_OK);

  auto callbacks = source.Callbacks(false);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://save-only", kMemoryOptions,
                                      binary.data(), binary.size(), &callbacks, &save_only.value),
            VXCORE_OK);
  ASSERT_EQ(source.loads, 0);
  ASSERT_EQ(vxcore_buffer_save(context.value, save_only.value), VXCORE_OK);
  ASSERT_EQ(source.persisted, binary);
  ASSERT_EQ(vxcore_buffer_reload(context.value, save_only.value), VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(vxcore_buffer_close(context.value, save_only.value), VXCORE_OK);

  callbacks = source.Callbacks();
  const auto root_path = fs_path_to_utf8(directory.path());
  const auto options = nlohmann::json({{"displayName", "Readonly"},
                                       {"editorType", "text"},
                                       {"readOnly", true},
                                       {"resourceBasePath", root_path}})
                           .dump();
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://readonly", options.c_str(), nullptr, 0,
                                      &callbacks, &readonly.value),
            VXCORE_OK);
  ASSERT_FALSE(memory_buffer_facts(context.value, readonly.value).at("canSave").get<bool>());
  ASSERT_TRUE(memory_buffer_facts(context.value, readonly.value).at("readOnly").get<bool>());
  ASSERT_EQ(vxcore_buffer_set_content_raw(context.value, readonly.value, "bad", 3),
            VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(vxcore_buffer_save(context.value, readonly.value), VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, readonly.value, &snapshot.value),
            VXCORE_ERR_READ_ONLY);
  ASSERT_EQ(assert_memory_body(context.value, readonly.value, binary, 0, false), 0);
  source.persisted = "updated externally";
  ASSERT_EQ(vxcore_buffer_reload(context.value, readonly.value), VXCORE_OK);
  ASSERT_EQ(assert_memory_body(context.value, readonly.value, source.persisted, 1, false), 0);
  ASSERT_EQ(
      vxcore_buffer_get_resource_base_path(context.value, readonly.value, &resource_base.value),
      VXCORE_OK);
  ASSERT_EQ(std::string(resource_base.value), root_path);
  const std::string resource("asset\0bytes", 11);
  write_file(root_path + "/resource.bin", resource);
  ASSERT_EQ(vxcore_buffer_read_resource(context.value, readonly.value, "resource.bin",
                                        capture_encryption_resource, &capture),
            VXCORE_OK);
  ASSERT_EQ(capture.bytes, resource);
  ASSERT_EQ(vxcore_buffer_read_resource(context.value, readonly.value, "../outside.bin",
                                        capture_encryption_resource, &capture),
            VXCORE_ERR_INVALID_PARAM);
  ASSERT_EQ(capture.calls, 1);
  ASSERT_EQ(vxcore_buffer_get_assets_folder(context.value, scratch.value, &output.value),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_EQ(
      vxcore_buffer_insert_asset_raw(context.value, scratch.value, "asset", "x", 1, &output.value),
      VXCORE_ERR_UNSUPPORTED);
  return 0;
}

int test_memory_buffer_open_failures_and_ownership() {
  MemorySourceState source, rejected;
  EncryptionTestContext context;
  ASSERT_EQ(vxcore_context_create(nullptr, &context.value), VXCORE_OK);
  auto callbacks = source.Callbacks();
  EncryptionTestString id, duplicate, widget;
  source.load_error = VXCORE_ERR_IO;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://ownership", kMemoryOptions, nullptr, 0,
                                      &callbacks, &id.value),
            VXCORE_ERR_IO);
  ASSERT_NULL(id.value);
  ASSERT_EQ(source.destroys, 0);
  source.throw_load = true;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://ownership", kMemoryOptions, nullptr, 0,
                                      &callbacks, &id.value),
            VXCORE_ERR_UNKNOWN);
  ASSERT_EQ(source.destroys, 0);
  source.throw_load = false;
  source.load_error = VXCORE_OK;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://ownership", kMemoryOptions, nullptr, 0,
                                      &callbacks, &id.value),
            VXCORE_OK);
  callbacks = rejected.Callbacks();
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://ownership", kMemoryOptions, "different",
                                      9, &callbacks, &duplicate.value),
            VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_NULL(duplicate.value);
  ASSERT_EQ(rejected.loads, 0);
  ASSERT_EQ(rejected.destroys, 0);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://ownership", "{", nullptr, 0, &callbacks,
                                      &duplicate.value),
            VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_EQ(vxcore_buffer_open_virtual(context.value, "vx://ownership", &duplicate.value),
            VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_NULL(duplicate.value);
  ASSERT_EQ(vxcore_buffer_open_virtual(context.value, "vx://widget-collision", &widget.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://widget-collision", kMemoryOptions,
                                      nullptr, 0, &callbacks, &duplicate.value),
            VXCORE_ERR_ALREADY_EXISTS);
  for (const auto *address : {"", "vx://", "file.txt"}) {
    ASSERT_EQ(vxcore_buffer_open_memory(context.value, address, kMemoryOptions, nullptr, 0,
                                        &callbacks, &duplicate.value),
              VXCORE_ERR_INVALID_PARAM);
  }
  for (const auto *options :
       {"[]", "{}", R"({"displayName":"d","editorType":""})",
        R"({"displayName":"d","editorType":"text","readOnly":1})",
        R"({"displayName":"d","editorType":"text","resourceBasePath":"."})"}) {
    ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://invalid", options, nullptr, 0,
                                        &callbacks, &duplicate.value),
              VXCORE_ERR_INVALID_PARAM);
  }
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://invalid", "{", nullptr, 0, &callbacks,
                                      &duplicate.value),
            VXCORE_ERR_JSON_PARSE);
  ASSERT_EQ(rejected.loads, 0);
  ASSERT_EQ(rejected.destroys, 0);
  ASSERT_EQ(vxcore_buffer_close(context.value, id.value), VXCORE_OK);
  ASSERT_EQ(source.destroys, 1);

  struct ReentrantOpen {
    VxCoreContextHandle context;
    VxCoreError memory_error = VXCORE_OK;
    VxCoreError widget_error = VXCORE_OK;
    static VxCoreError Load(void *userdata, VxCoreBufferContentSink, void *) {
      auto &self = *static_cast<ReentrantOpen *>(userdata);
      EncryptionTestString memory, widget;
      self.memory_error = vxcore_buffer_open_memory(self.context, "vx://opening", kMemoryOptions,
                                                    nullptr, 0, nullptr, &memory.value);
      self.widget_error = vxcore_buffer_open_virtual(self.context, "vx://opening", &widget.value);
      return VXCORE_OK;
    }
  } opening{context.value};
  const VxCoreBufferContentCallbacks recursive{&opening, ReentrantOpen::Load, nullptr, nullptr};
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://opening", kMemoryOptions, nullptr, 0,
                                      &recursive, &duplicate.value),
            VXCORE_OK);
  ASSERT_EQ(opening.memory_error, VXCORE_ERR_ALREADY_EXISTS);
  ASSERT_EQ(opening.widget_error, VXCORE_ERR_ALREADY_EXISTS);
  return 0;
}

int test_memory_buffer_prepared_save_transitions() {
  MemorySourceState source;
  EncryptionTestContext context;
  ASSERT_EQ(vxcore_context_create(nullptr, &context.value), VXCORE_OK);
  const auto callbacks = source.Callbacks();
  EncryptionTestString id, other;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://snapshot", kMemoryOptions, nullptr, 0,
                                      &callbacks, &id.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://other", kMemoryOptions, nullptr, 0,
                                      nullptr, &other.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context.value, id.value, "first", 5), VXCORE_OK);
  MemorySaveHandle first;
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, id.value, &first.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, first.value),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_TRUE(source.writes.empty());
  source.block_save = true;
  MemorySaveWorker worker(source, first.value);
  ASSERT_TRUE(worker.WaitStarted());
  ASSERT_EQ(vxcore_buffer_execute_save(first.value), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, first.value),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_reload(context.value, id.value), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context.value, id.value, "second", 6), VXCORE_OK);
  worker.Finish();
  ASSERT_EQ(worker.result, VXCORE_OK);
  ASSERT_EQ(source.persisted, "first");
  ASSERT_EQ(source.writes.size(), size_t(1));
  ASSERT_EQ(vxcore_buffer_execute_save(first.value), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, other.value, first.value),
            VXCORE_ERR_INVALID_STATE);
  VxCoreError wrong_thread = VXCORE_OK;
  std::thread wrong_owner(
      [&]() { wrong_thread = vxcore_buffer_complete_save(context.value, id.value, first.value); });
  wrong_owner.join();
  ASSERT_EQ(wrong_thread, VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, first.value), VXCORE_OK);
  ASSERT_EQ(assert_memory_body(context.value, id.value, "second", 2, true), 0);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, first.value),
            VXCORE_ERR_INVALID_STATE);

  MemorySaveHandle failed;
  source.save_error = VXCORE_ERR_IO;
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, id.value, &failed.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(failed.value), VXCORE_ERR_IO);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, failed.value), VXCORE_ERR_IO);
  ASSERT_EQ(assert_memory_body(context.value, id.value, "second", 2, true), 0);
  ASSERT_EQ(source.persisted, "first");
  ASSERT_EQ(vxcore_buffer_execute_save(failed.value), VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(source.writes.size(), size_t(2));
  MemorySaveHandle current;
  source.save_error = VXCORE_OK;
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, id.value, &current.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(current.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, current.value), VXCORE_OK);
  ASSERT_EQ(assert_memory_body(context.value, id.value, "second", 2, false), 0);
  ASSERT_EQ(source.persisted, "second");
  return 0;
}

int test_memory_buffer_prepared_save_lifetime() {
  MemorySourceState original, replacement, detached;
  EncryptionTestContext context;
  ASSERT_EQ(vxcore_context_create(nullptr, &context.value), VXCORE_OK);
  auto callbacks = original.Callbacks(false);
  EncryptionTestString id, reopened, detached_id;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://lifetime", kMemoryOptions, "original", 8,
                                      &callbacks, &id.value),
            VXCORE_OK);
  MemorySaveHandle saved;
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, id.value, &saved.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_close(context.value, id.value), VXCORE_OK);
  ASSERT_EQ(original.destroys, 0);
  callbacks = replacement.Callbacks(false);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://lifetime", kMemoryOptions, "replacement",
                                      11, &callbacks, &reopened.value),
            VXCORE_OK);
  ASSERT_NE(std::string(id.value), std::string(reopened.value));
  ASSERT_EQ(vxcore_buffer_set_content_raw(context.value, reopened.value, "new edit", 8), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(saved.value), VXCORE_OK);
  ASSERT_EQ(original.persisted, "original");
  ASSERT_TRUE(replacement.writes.empty());
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, id.value, saved.value),
            VXCORE_ERR_BUFFER_NOT_FOUND);
  ASSERT_EQ(vxcore_buffer_complete_save(context.value, reopened.value, saved.value),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(assert_memory_body(context.value, reopened.value, "new edit", 1, true), 0);
  vxcore_buffer_save_free(saved.value);
  saved.value = nullptr;
  ASSERT_EQ(original.destroys, 1);

  callbacks = detached.Callbacks(false);
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://context-gone", kMemoryOptions,
                                      "retained", 8, &callbacks, &detached_id.value),
            VXCORE_OK);
  MemorySaveHandle contextless;
  ASSERT_EQ(vxcore_buffer_prepare_save(context.value, detached_id.value, &contextless.value),
            VXCORE_OK);
  vxcore_context_destroy(context.value);
  context.value = nullptr;
  ASSERT_EQ(replacement.destroys, 1);
  ASSERT_EQ(detached.destroys, 0);
  ASSERT_EQ(vxcore_buffer_execute_save(contextless.value), VXCORE_OK);
  ASSERT_EQ(detached.persisted, "retained");
  vxcore_buffer_save_free(contextless.value);
  contextless.value = nullptr;
  ASSERT_EQ(detached.destroys, 1);
  return 0;
}

int test_memory_buffer_session_preserves_live_workspace() {
  BufferTestTempDirectory directory;
  ASSERT_TRUE(directory.valid());
  EncryptionTestContext context;
  ASSERT_EQ(vxcore_context_create(nullptr, &context.value), VXCORE_OK);
  EncryptionTestString memory, file, workspace, preview, workspace_before, session, workspace_after;
  ASSERT_EQ(vxcore_buffer_open_memory(context.value, "vx://session", kMemoryOptions, "unsaved", 7,
                                      nullptr, &memory.value),
            VXCORE_OK);
  const auto path = fs_path_to_utf8(directory.path() / "persisted.txt");
  write_file(path, "file");
  ASSERT_EQ(vxcore_buffer_open(context.value, nullptr, path.c_str(), &file.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_create(context.value, "Memory session", &workspace.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_create_preview(context.value, "Preview", &preview.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_add_buffer(context.value, workspace.value, file.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_add_buffer(context.value, workspace.value, memory.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_add_buffer(context.value, preview.value, file.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_add_buffer(context.value, preview.value, memory.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_set_current_buffer(context.value, workspace.value, memory.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_set_buffer_metadata(context.value, workspace.value, memory.value,
                                                 R"({"cursor":42})"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_set_buffer_metadata(context.value, workspace.value, file.value,
                                                 R"({"cursor":3})"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_set_buffer_metadata(context.value, workspace.value, "unknown-buffer",
                                                 R"({"cursor":9})"),
            VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_get(context.value, workspace.value, &workspace_before.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_prepare_shutdown(context.value), VXCORE_OK);
  ASSERT_EQ(vxcore_context_get_session_config(context.value, &session.value), VXCORE_OK);
  const auto saved = nlohmann::json::parse(session.value);
  for (const auto &buffer : saved.at("buffers")) ASSERT_NE(buffer.at("id"), memory.value);
  bool found = false;
  for (const auto &record : saved.at("workspaces")) {
    ASSERT_NE(record.at("id"), preview.value);
    if (record.at("id") != workspace.value) continue;
    found = true;
    ASSERT_EQ(record.at("bufferIds"), nlohmann::json::array({file.value}));
    ASSERT_EQ(record.at("currentBufferId"), "");
    ASSERT_FALSE(record.at("bufferMetadata").contains(memory.value));
    ASSERT_EQ(record.at("bufferMetadata").at(file.value).at("cursor"), 3);
    ASSERT_EQ(record.at("bufferMetadata").at("unknown-buffer").at("cursor"), 9);
  }
  ASSERT_TRUE(found);
  ASSERT_EQ(vxcore_cancel_shutdown(context.value), VXCORE_OK);
  ASSERT_EQ(vxcore_workspace_get(context.value, workspace.value, &workspace_after.value),
            VXCORE_OK);
  ASSERT_EQ(nlohmann::json::parse(workspace_before.value),
            nlohmann::json::parse(workspace_after.value));
  ASSERT_EQ(assert_memory_body(context.value, memory.value, "unsaved", 0, false), 0);
  return 0;
}

int test_prepared_save_rejects_file_and_encrypted_buffers() {
  EncryptionFixture fixture;
  ASSERT_EQ(fixture.error, VXCORE_OK);
  const auto context = fixture.context.value;
  const auto notebook = fixture.notebook_id.value;
  EncryptionTestString ordinary, protected_id, protected_buffer;
  const auto path = fixture.path + "/ordinary.txt";
  write_file(path, "ordinary");
  ASSERT_EQ(vxcore_buffer_open(context, nullptr, path.c_str(), &ordinary.value), VXCORE_OK);
  MemorySaveHandle handle;
  ASSERT_EQ(vxcore_buffer_prepare_save(context, ordinary.value, &handle.value),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(handle.value);
  ASSERT_EQ(read_file_content(path), "ordinary");
  ASSERT_EQ(initialize_test_encryption(context, notebook), VXCORE_OK);
  ASSERT_EQ(vxcore_encryption_create_note(context, notebook, "", "prepared.txt", "text", "secret",
                                          6, &protected_id.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_open_by_node_id(context, protected_id.value, &protected_buffer.value),
            VXCORE_OK);
  const auto protected_path = fixture.path + "/prepared.txt.vne";
  const auto encrypted = read_file_content(protected_path);
  ASSERT_EQ(encrypted.substr(0, 8), std::string("VNOTEE1\0", 8));
  ASSERT_EQ(vxcore_buffer_prepare_save(context, protected_buffer.value, &handle.value),
            VXCORE_ERR_UNSUPPORTED);
  ASSERT_NULL(handle.value);
  ASSERT_EQ(read_file_content(protected_path), encrypted);
  ASSERT_EQ(vxcore_buffer_set_content_raw(context, protected_buffer.value, "updated", 7),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_save(context, protected_buffer.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_reload(context, protected_buffer.value), VXCORE_OK);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(context, protected_buffer.value, &data, &size),
            VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), "updated");
  return 0;
}

int test_attachment_metadata_failures_preserve_bytes_and_disk_truth() {
  int failures = 0;
#ifdef _WIN32
  const bool blockers[] = {false, true};
#else
  const bool blockers[] = {false};
#endif
  for (const bool readonly : blockers) {
    for (const std::string operation : {"insert", "rename", "delete"}) {
      const auto fixture = get_test_path("attachment_metadata_failure_" + operation +
                                         (readonly ? "_readonly" : "_directory"));
      const auto root = fixture + "/notebook";
      cleanup_test_dir(fixture);
      VxCoreContextHandle ctx = nullptr;
      // BufferTestTempDirectory already isolates the ordinary core test roots.
      ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
      char *book = nullptr, *note = nullptr, *buffer = nullptr, *name = nullptr, *folder = nullptr;
      ASSERT_EQ(vxcore_notebook_create(ctx, root.c_str(), R"({"name":"Attachment failure"})",
                                       VXCORE_NOTEBOOK_BUNDLED, &book),
                VXCORE_OK);
      ASSERT_EQ(vxcore_file_create(ctx, book, ".", "Note.md", &note), VXCORE_OK);
      ASSERT_EQ(vxcore_buffer_open_by_node_id(ctx, note, &buffer), VXCORE_OK);
      const auto source = root + "/payload.bin";
      const std::string bytes("\0\xffpayload", 9);
      write_file(source, bytes);
      if (operation != "insert") {
        ASSERT_EQ(vxcore_buffer_insert_attachment(ctx, buffer, source.c_str(), &name), VXCORE_OK);
        vxcore_string_free(name);
        name = nullptr;
      }
      ASSERT_EQ(vxcore_buffer_get_attachments_folder(ctx, buffer, &folder), VXCORE_OK);
      const std::string assets(folder);
      vxcore_string_free(folder);
      folder = nullptr;
      const auto metadata = utf8_to_fs_path(root + "/vx_notebook/contents/vx.json");
      const auto saved = utf8_to_fs_path(root + "/vx_notebook/contents/vx.json.saved");
      const auto metadata_before = read_file_content(fs_path_to_utf8(metadata));
      // The directory blocker rejects publication even on root-run POSIX hosts.
      // Windows additionally exercises a real read-only existing config.
      if (!readonly) {
        std::filesystem::rename(metadata, saved);
        std::filesystem::create_directory(metadata);
      }
#ifdef _WIN32
      const DWORD attributes = GetFileAttributesW(metadata.c_str());
      if (readonly) {
        ASSERT_NE(attributes, INVALID_FILE_ATTRIBUTES);
        ASSERT_TRUE(SetFileAttributesW(metadata.c_str(), attributes | FILE_ATTRIBUTE_READONLY));
      }
#endif
      VxCoreError error = VXCORE_OK;
      if (operation == "insert")
        error = vxcore_buffer_insert_attachment(ctx, buffer, source.c_str(), &name);
      else if (operation == "rename")
        error = vxcore_buffer_rename_attachment(ctx, buffer, "payload.bin", "renamed.bin", &name);
      else
        error = vxcore_buffer_delete_attachment(ctx, buffer, "payload.bin");
      if (!readonly) {
        std::filesystem::remove(metadata);
        std::filesystem::rename(saved, metadata);
      }
#ifdef _WIN32
      if (readonly) ASSERT_TRUE(SetFileAttributesW(metadata.c_str(), attributes));
#endif
      ASSERT_EQ(read_file_content(fs_path_to_utf8(metadata)), metadata_before);
      char *listed = nullptr;
      const auto listed_error = vxcore_buffer_list_attachments(ctx, buffer, &listed);
      const auto actual =
          listed_error == VXCORE_OK ? nlohmann::json::parse(listed) : nlohmann::json();
      vxcore_string_free(listed);
      const auto expected =
          operation == "insert" ? nlohmann::json::array() : nlohmann::json::array({"payload.bin"});
      const auto physical = assets + (operation == "rename" ? "/renamed.bin" : "/payload.bin");
      const bool preserved = read_file_content(physical) == bytes;
      const bool truthful = listed_error == VXCORE_OK && actual == expected;
      std::cout << "  Attachment " << operation << (readonly ? " readonly" : " directory")
                << ": status=" << error << ", bytes=" << preserved << ", diskTruth=" << truthful
                << std::endl;
      if (error == VXCORE_OK || !preserved || !truthful) ++failures;
      ASSERT_EQ(read_file_content(source), bytes);
      if (operation == "rename") ASSERT_FALSE(path_exists(assets + "/payload.bin"));
      listed = nullptr;
      ASSERT_EQ(vxcore_buffer_list_unindexed_attachments(ctx, buffer, &listed), VXCORE_OK);
      const auto unindexed =
          operation == "delete"
              ? nlohmann::json::array()
              : nlohmann::json::array({operation == "rename" ? "renamed.bin" : "payload.bin"});
      ASSERT_EQ(nlohmann::json::parse(listed), unindexed);
      vxcore_string_free(listed);

      // Reopening must agree with the same authoritative metadata, not a cache
      // vector that was speculatively changed before failed publication.
      ASSERT_EQ(vxcore_buffer_close(ctx, buffer), VXCORE_OK);
      ASSERT_EQ(vxcore_notebook_close(ctx, book), VXCORE_OK);
      vxcore_string_free(buffer);
      buffer = nullptr;
      vxcore_string_free(book);
      book = nullptr;
      ASSERT_EQ(vxcore_notebook_open(ctx, root.c_str(), &book), VXCORE_OK);
      char *reopened_config = nullptr;
      ASSERT_EQ(vxcore_node_get_config(ctx, book, "Note.md", &reopened_config), VXCORE_OK);
      ASSERT_EQ(nlohmann::json::parse(reopened_config).at("id"), std::string(note));
      vxcore_string_free(reopened_config);
      // Resolve the explicit path; the freshly reopened derived ID index is lazy.
      ASSERT_EQ(vxcore_buffer_open(ctx, book, "Note.md", &buffer), VXCORE_OK);
      listed = nullptr;
      ASSERT_EQ(vxcore_buffer_list_attachments(ctx, buffer, &listed), VXCORE_OK);
      ASSERT_EQ(nlohmann::json::parse(listed), expected);
      vxcore_string_free(listed);
      ASSERT_EQ(read_file_content(physical), bytes);
      ASSERT_EQ(vxcore_buffer_close(ctx, buffer), VXCORE_OK);
      ASSERT_EQ(vxcore_notebook_close(ctx, book), VXCORE_OK);
      ASSERT_EQ(vxcore_prepare_shutdown(ctx), VXCORE_OK);
      vxcore_string_free(name);
      vxcore_string_free(buffer);
      vxcore_string_free(note);
      vxcore_string_free(book);
      vxcore_context_destroy(ctx);
      cleanup_test_dir(fixture);
    }
  }
  ASSERT_EQ(failures, 0);
  return 0;
}

namespace {
struct LinkSaveFixture {
  EncryptionFixture notebook;
  EncryptionTestString source, target, buffer;

  int Init() {
    ASSERT_EQ(notebook.error, VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(Context(), Book(), ".", "source.md", &source.value), VXCORE_OK);
    ASSERT_EQ(vxcore_file_create(Context(), Book(), ".", "target.md", &target.value), VXCORE_OK);
    ASSERT_EQ(vxcore_node_update_metadata(Context(), Book(), "source.md",
                                          R"({"color":"blue","plugin":{"retained":[1,2]}})"),
              VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_open(Context(), Book(), "source.md", &buffer.value), VXCORE_OK);
    return 0;
  }
  VxCoreContextHandle Context() const { return notebook.context.value; }
  const char *Book() const { return notebook.notebook_id.value; }
  std::string BodyPath() const { return notebook.path + "/source.md"; }
  std::string ConfigPath() const { return notebook.path + "/vx_notebook/contents/vx.json"; }
  std::string TransferPath() const { return notebook.path + "/vx_notebook/vx_transfer"; }
  nlohmann::json Metadata() const {
    const auto config = nlohmann::json::parse(read_file_content(ConfigPath()));
    for (const auto &file : config.at("files")) {
      if (file.at("id") == source.value) return file.value("metadata", nlohmann::json::object());
    }
    return nullptr;
  }
  nlohmann::json Bindings() const { return Metadata().value("links", nlohmann::json::array()); }
  VxCoreError Prepare(MemorySaveHandle &save, const std::string &body, const std::string &utf8,
                      const nlohmann::json &draft) {
    const auto expected = Bindings().dump();
    const auto bindings = draft.dump();
    return vxcore_buffer_prepare_note_link_save(Context(), buffer.value, body.data(), body.size(),
                                                utf8.data(), utf8.size(), bindings.c_str(),
                                                expected.c_str(), &save.value);
  }
  int Save(const std::string &body, const std::string &utf8, const nlohmann::json &draft) {
    MemorySaveHandle save;
    ASSERT_EQ(Prepare(save, body, utf8, draft), VXCORE_OK);
    VxCoreError executed = VXCORE_ERR_UNKNOWN;
    std::thread worker([&]() { executed = vxcore_buffer_execute_save(save.value); });
    worker.join();
    ASSERT_EQ(executed, VXCORE_OK);
    bool installed = true, body_durable = false, metadata_durable = false;
    ASSERT_EQ(vxcore_buffer_save_status(save.value, &installed, &body_durable, &metadata_durable),
              VXCORE_OK);
    ASSERT_FALSE(installed);
    ASSERT_TRUE(body_durable);
    ASSERT_TRUE(metadata_durable);
    ASSERT_EQ(vxcore_buffer_complete_save(Context(), buffer.value, save.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_save_status(save.value, &installed, &body_durable, &metadata_durable),
              VXCORE_OK);
    ASSERT_TRUE(installed);
    ASSERT_EQ(read_file_content(BodyPath()), body);
    ASSERT_EQ(Metadata().at("color"), "blue");
    ASSERT_EQ(Metadata().at("plugin"), nlohmann::json({{"retained", {1, 2}}}));
    return 0;
  }
  int Fault(const std::string &fault) {
    auto config = nlohmann::json::parse(read_file_content(notebook.config_path()));
    config["metadata"]["testNoteLinkSaveFault"] = fault;
    ASSERT_EQ(vxcore_notebook_update_config(Context(), Book(), config.dump().c_str()), VXCORE_OK);
    return 0;
  }
  int SaveSibling() {
    EncryptionTestString sibling;
    ASSERT_EQ(vxcore_buffer_open(Context(), Book(), "target.md", &sibling.value), VXCORE_OK);
    MemorySaveHandle save;
    ASSERT_EQ(vxcore_buffer_prepare_note_link_save(Context(), sibling.value, "sibling", 7,
                                                   "sibling", 7, "[]", "[]", &save.value),
              VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_complete_save(Context(), sibling.value, save.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_close(Context(), sibling.value), VXCORE_OK);
    return 0;
  }
  VxCoreError Reopen(bool read_only = false) {
    auto error = vxcore_notebook_close(Context(), Book());
    if (error != VXCORE_OK) return error;
    vxcore_string_free(buffer.value);
    buffer.value = nullptr;
    vxcore_string_free(notebook.notebook_id.value);
    notebook.notebook_id.value = nullptr;
    return vxcore_notebook_open_ex(Context(), notebook.path.c_str(),
                                   read_only ? R"({"readOnly":true})" : "{}",
                                   &notebook.notebook_id.value);
  }
};

nlohmann::json OneBinding(const std::string &url, const std::string &id) {
  return nlohmann::json::array({{{"url", url}, {"targetId", id}}});
}
}  // namespace

int test_note_link_ordinary_save_and_backup_registration() {
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  const std::string body =
      "[one](target.md#anchor) and [two][ref]\r\n\r\n[ref]: target.md#anchor\r\n";
  ASSERT_EQ(vxcore_buffer_set_content_raw(fixture.Context(), fixture.buffer.value, body.data(),
                                          body.size()),
            VXCORE_OK);
  const auto before = read_file_content(fixture.ConfigPath());
  ASSERT_EQ(vxcore_buffer_write_backup(fixture.Context(), fixture.buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.ConfigPath()), before);
  // Ordinary save writes body only and does not mutate vx.json link metadata.
  ASSERT_EQ(vxcore_buffer_save(fixture.Context(), fixture.buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.BodyPath()), body);
  ASSERT_EQ(read_file_content(fixture.ConfigPath()), before);
  // Explicit paired note-link save still registers links and preserves metadata.
  ASSERT_EQ(fixture.Save(body, body, nlohmann::json::array()), 0);
  ASSERT_EQ(fixture.Bindings(), OneBinding("target.md#anchor", fixture.target.value));
  ASSERT_EQ(fixture.Metadata().at("color"), "blue");
  const std::string last = "[last](target.md#anchor)\n";
  ASSERT_EQ(fixture.Save(last, last, fixture.Bindings()), 0);
  ASSERT_EQ(fixture.Bindings().size(), size_t(1));
  ASSERT_EQ(fixture.Save("no links\n", "no links\n", fixture.Bindings()), 0);
  ASSERT_TRUE(fixture.Bindings().empty());
  ASSERT_EQ(vxcore_buffer_set_content_raw(fixture.Context(), fixture.buffer.value, body.data(),
                                          body.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_write_backup(fixture.Context(), fixture.buffer.value), VXCORE_OK);
  ASSERT_TRUE(fixture.Bindings().empty());
  ASSERT_EQ(vxcore_buffer_recover_backup(fixture.Context(), fixture.buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.BodyPath()), body);
  // Explicit single-file sync updates vx.json + SQLite without blocking ordinary save.
  int changed = 0;
  ASSERT_EQ(vxcore_note_links_sync_file(fixture.Context(), fixture.Book(), "source.md",
                                        fixture.source.value, body.data(), body.size(), "[]", 0,
                                        &changed),
            VXCORE_OK);
  ASSERT_EQ(changed, 1);
  ASSERT_EQ(fixture.Bindings(), OneBinding("target.md#anchor", fixture.target.value));
  return 0;
}

int test_note_link_exact_encoded_snapshot_undo_redo() {
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  const std::string missing_id = "12345678-1234-4234-8234-123456789abc";
  const auto old_binding = OneBinding("missing.md?q=1#old", missing_id);
  const auto new_binding = OneBinding("relocated.md?q=1#old", missing_id);
  const std::string old_body = "[label](missing.md?q=1#old)\r\n";
  const std::string new_body = "[label](relocated.md?q=1#old)\r\n";
  ASSERT_EQ(fixture.Save(old_body, old_body, old_binding), 0);
  ASSERT_EQ(fixture.Save(new_body, new_body, new_binding), 0);
  ASSERT_EQ(fixture.Bindings(), new_binding);
  // The previous committed config no longer knows the old key. Undo carries
  // its captured UUID even though both old and new target paths are unresolved.
  ASSERT_EQ(fixture.Save(old_body, old_body, old_binding), 0);
  ASSERT_EQ(fixture.Bindings(), old_binding);
  ASSERT_EQ(fixture.Reopen(), VXCORE_OK);
  ASSERT_EQ(fixture.Bindings(), old_binding);
  ASSERT_EQ(
      vxcore_buffer_open(fixture.Context(), fixture.Book(), "source.md", &fixture.buffer.value),
      VXCORE_OK);
  std::string encoded("\xFF\xFE", 2);
  for (char c : new_body) {
    encoded.push_back(c);
    encoded.push_back('\0');
  }
  ASSERT_EQ(fixture.Save(encoded, new_body, new_binding), 0);
  ASSERT_EQ(fixture.Bindings(), new_binding);
  const auto revision = memory_buffer_facts(fixture.Context(), fixture.buffer.value).at("revision");
  ASSERT_EQ(fixture.Save(encoded, new_body, new_binding), 0);
  ASSERT_EQ(memory_buffer_facts(fixture.Context(), fixture.buffer.value).at("revision").get<int>(),
            revision.get<int>() + 1);
  ASSERT_EQ(vxcore_buffer_save(fixture.Context(), fixture.buffer.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.BodyPath()), encoded);
  ASSERT_EQ(fixture.Bindings(), new_binding);
  return 0;
}

int test_note_link_snapshot_supersession_and_single_use() {
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  std::string body = "[saved](target.md)\n";
  const auto original = body;
  const auto before = read_file_content(fixture.ConfigPath());
  {
    MemorySaveHandle skipped;
    ASSERT_EQ(fixture.Prepare(skipped, body, body, {}), VXCORE_ERR_INVALID_PARAM);
    ASSERT_EQ(fixture.Prepare(skipped, body, body, nlohmann::json::array()), VXCORE_OK);
  }
  ASSERT_EQ(read_file_content(fixture.ConfigPath()), before);
  ASSERT_TRUE(read_file_content(fixture.BodyPath()).empty());
  MemorySaveHandle save;
  ASSERT_EQ(fixture.Prepare(save, body, body, nlohmann::json::array()), VXCORE_OK);
  body = "newer unrelated editor bytes";
  ASSERT_EQ(vxcore_buffer_set_content_raw(fixture.Context(), fixture.buffer.value, body.data(),
                                          body.size()),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
            VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_ERR_INVALID_STATE);
  VxCoreError wrong_owner = VXCORE_OK;
  std::thread other_thread([&]() {
    wrong_owner = vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value);
  });
  other_thread.join();
  ASSERT_EQ(wrong_owner, VXCORE_ERR_INVALID_STATE);
  ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
            VXCORE_OK);
  bool installed = true, body_durable = false, metadata_durable = false;
  ASSERT_EQ(vxcore_buffer_save_status(save.value, &installed, &body_durable, &metadata_durable),
            VXCORE_OK);
  ASSERT_FALSE(installed);
  ASSERT_TRUE(body_durable && metadata_durable);
  ASSERT_EQ(read_file_content(fixture.BodyPath()), original);
  ASSERT_EQ(fixture.Bindings(), OneBinding("target.md", fixture.target.value));
  ASSERT_EQ(memory_buffer_facts(fixture.Context(), fixture.buffer.value).at("modified"), true);
  const void *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(vxcore_buffer_get_content_raw(fixture.Context(), fixture.buffer.value, &data, &size),
            VXCORE_OK);
  ASSERT_EQ(std::string(static_cast<const char *>(data), size), body);
  ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
            VXCORE_ERR_INVALID_STATE);
  return 0;
}

int test_note_link_save_foreign_preconditions() {
  for (const bool change_body : {false, true}) {
    LinkSaveFixture fixture;
    ASSERT_EQ(fixture.Init(), 0);
    const std::string body = "[saved](target.md)\n";
    MemorySaveHandle save;
    ASSERT_EQ(fixture.Prepare(save, body, body, nlohmann::json::array()), VXCORE_OK);
    const auto changed_path = change_body ? fixture.BodyPath() : fixture.ConfigPath();
    std::string foreign = "foreign body";
    if (!change_body) {
      auto config = nlohmann::json::parse(read_file_content(changed_path));
      config["id"] = "12345678-1234-4234-8234-123456789abc";
      foreign = config.dump(2);
    }
    create_test_file(changed_path, foreign);
    ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
              VXCORE_ERR_FILE_CHANGED_OUTSIDE);
    ASSERT_EQ(read_file_content(changed_path), foreign);
    ASSERT_TRUE(fixture.Bindings().empty());
    ASSERT_EQ(memory_buffer_facts(fixture.Context(), fixture.buffer.value).at("modified"), true);
  }
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  ASSERT_EQ(fixture.Save("[link](target.md)", "[link](target.md)", nlohmann::json::array()), 0);
  MemorySaveHandle conflicting;
  ASSERT_EQ(vxcore_buffer_prepare_note_link_save(fixture.Context(), fixture.buffer.value,
                                                 "[link](target.md)", 17, "[link](target.md)", 17,
                                                 "[]", "[]", &conflicting.value),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_NULL(conflicting.value);
  ASSERT_EQ(fixture.Prepare(conflicting, "[link](target.md)", "[link](target.md)",
                            OneBinding("target.md", "12345678-1234-4234-8234-123456789abc")),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_NULL(conflicting.value);
  MemorySaveHandle admitted;
  ASSERT_EQ(fixture.Prepare(admitted, "[link](target.md)", "[link](target.md)", fixture.Bindings()),
            VXCORE_OK);
  auto external_config = nlohmann::json::parse(read_file_content(fixture.ConfigPath()));
  for (auto &file : external_config["files"]) {
    if (file["id"] == fixture.source.value) {
      file["metadata"]["links"] = OneBinding("target.md", "12345678-1234-4234-8234-123456789abc");
    }
  }
  const auto external_bytes = external_config.dump(2);
  create_test_file(fixture.ConfigPath(), external_bytes);
  ASSERT_EQ(vxcore_buffer_execute_save(admitted.value), VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, admitted.value),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_EQ(read_file_content(fixture.ConfigPath()), external_bytes);
  ASSERT_EQ(read_file_content(fixture.BodyPath()), "[link](target.md)");
  create_test_file(fixture.BodyPath(), "modified since last successful snapshot");
  ASSERT_EQ(fixture.Prepare(conflicting, "new", "new", fixture.Bindings()),
            VXCORE_ERR_FILE_CHANGED_OUTSIDE);
  ASSERT_NULL(conflicting.value);
  return 0;
}

int test_note_link_journal_failures_and_restart_recovery() {
  for (const std::string fault : {"journal", "body", "config", "afterConfig", "cleanup"}) {
    LinkSaveFixture fixture;
    ASSERT_EQ(fixture.Init(), 0);
    ASSERT_EQ(fixture.Fault(fault), 0);
    EncryptionTestString initial_tags;
    ASSERT_EQ(vxcore_tag_count_files_by_tag(fixture.Context(), fixture.Book(), &initial_tags.value),
              VXCORE_OK);
    const std::string body = "[authorized](target.md#restart) #durable\r\n";
    MemorySaveHandle save;
    ASSERT_EQ(fixture.Prepare(save, body, body, nlohmann::json::array()), VXCORE_OK);
    const auto expected = fault == "cleanup" ? VXCORE_OK : VXCORE_ERR_IO;
    ASSERT_EQ(vxcore_buffer_execute_save(save.value), expected);
    ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
              expected);
    bool installed = false, body_durable = false, metadata_durable = false;
    ASSERT_EQ(vxcore_buffer_save_status(save.value, &installed, &body_durable, &metadata_durable),
              VXCORE_OK);
    ASSERT_TRUE(installed);
    ASSERT_EQ(body_durable, fault == "config" || fault == "afterConfig" || fault == "cleanup");
    ASSERT_EQ(metadata_durable, fault == "afterConfig" || fault == "cleanup");
    EncryptionTestString saved_tags;
    ASSERT_EQ(vxcore_tag_count_files_by_tag(fixture.Context(), fixture.Book(), &saved_tags.value),
              VXCORE_OK);
    ASSERT_EQ(std::string(saved_tags.value).find("durable") != std::string::npos, body_durable);
    ASSERT_EQ(
        memory_buffer_facts(fixture.Context(), fixture.buffer.value).at("modified").get<bool>(),
        fault != "cleanup");
    // Admission is owner-only and may overlap another source's worker phase.
    // A visible sibling journal must not reject Prepare or publish skipped work.
    {
      EncryptionTestString sibling;
      ASSERT_EQ(vxcore_buffer_open(fixture.Context(), fixture.Book(), "target.md", &sibling.value),
                VXCORE_OK);
      MemorySaveHandle waiting;
      ASSERT_EQ(vxcore_buffer_prepare_note_link_save(fixture.Context(), sibling.value, "waiting", 7,
                                                     "waiting", 7, "[]", "[]", &waiting.value),
                VXCORE_OK);
    }
    ASSERT_EQ(fixture.Reopen(), VXCORE_OK);
    if (fault == "journal") {
      ASSERT_TRUE(read_file_content(fixture.BodyPath()).empty());
      ASSERT_TRUE(fixture.Bindings().empty());
    } else {
      ASSERT_EQ(read_file_content(fixture.BodyPath()), body);
      ASSERT_EQ(fixture.Bindings(), OneBinding("target.md#restart", fixture.target.value));
    }
    ASSERT_EQ(fixture.Metadata().at("color"), "blue");
    if (fault == "cleanup") {
      ASSERT_FALSE(std::filesystem::is_empty(utf8_to_fs_path(fixture.TransferPath())));
      ASSERT_EQ(fixture.Fault(""), 0);
      ASSERT_EQ(fixture.SaveSibling(), 0);
    }
    ASSERT_TRUE(std::filesystem::is_empty(utf8_to_fs_path(fixture.TransferPath())));
  }
  return 0;
}

int test_note_link_recovery_refuses_foreign_bytes() {
  for (const bool change_body : {false, true}) {
    LinkSaveFixture fixture;
    ASSERT_EQ(fixture.Init(), 0);
    ASSERT_EQ(fixture.Fault("config"), 0);
    MemorySaveHandle save;
    ASSERT_EQ(
        fixture.Prepare(save, "[link](target.md)", "[link](target.md)", nlohmann::json::array()),
        VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_ERR_IO);
    ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
              VXCORE_ERR_IO);
    // A prepared journal remains an explicit recovery interlock, not a generic
    // invalid-state failure or permission to retry over the uncertain pair.
    MemorySaveHandle blocked;
    ASSERT_EQ(fixture.Prepare(blocked, "retry", "retry", fixture.Bindings()), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_execute_save(blocked.value), VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED);
    const auto changed_path = change_body ? fixture.BodyPath() : fixture.ConfigPath();
    std::string foreign = "external replacement, not this transaction";
    if (!change_body) {
      auto config = nlohmann::json::parse(read_file_content(changed_path));
      config["metadata"]["foreign"] = "preserve";
      foreign = config.dump();
    }
    create_test_file(changed_path, foreign);
    const auto journal_before = snapshot_attachment_test_tree(fixture.TransferPath());
    ASSERT_EQ(fixture.Reopen(), VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED);
    ASSERT_EQ(read_file_content(changed_path), foreign);
    ASSERT_EQ(snapshot_attachment_test_tree(fixture.TransferPath()), journal_before);
  }
  return 0;
}

int test_note_link_readonly_and_real_journal_obstruction() {
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  MemorySaveHandle save;
  ASSERT_EQ(vxcore_notebook_set_read_only(fixture.Context(), fixture.Book(), true), VXCORE_OK);
  ASSERT_EQ(
      fixture.Prepare(save, "[link](target.md)", "[link](target.md)", nlohmann::json::array()),
      VXCORE_ERR_READ_ONLY);
  ASSERT_NULL(save.value);
  ASSERT_EQ(vxcore_notebook_set_read_only(fixture.Context(), fixture.Book(), false), VXCORE_OK);
  ASSERT_EQ(vxcore_sync_set_apply_in_progress(fixture.Context(), fixture.Book(), 1), VXCORE_OK);
  ASSERT_EQ(
      fixture.Prepare(save, "[link](target.md)", "[link](target.md)", nlohmann::json::array()),
      VXCORE_ERR_SYNC_IN_PROGRESS);
  ASSERT_NULL(save.value);
  ASSERT_EQ(vxcore_sync_set_apply_in_progress(fixture.Context(), fixture.Book(), 0), VXCORE_OK);
  ASSERT_EQ(
      fixture.Prepare(save, "[link](target.md)", "[link](target.md)", nlohmann::json::array()),
      VXCORE_OK);
  // A real filesystem obstruction, independent of test-mode fault injection.
  std::filesystem::remove_all(utf8_to_fs_path(fixture.TransferPath()));
  create_test_file(fixture.TransferPath(), "occupied by unrelated bytes");
  ASSERT_NE(vxcore_buffer_execute_save(save.value), VXCORE_OK);
  ASSERT_NE(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, save.value),
            VXCORE_OK);
  ASSERT_TRUE(read_file_content(fixture.BodyPath()).empty());
  ASSERT_TRUE(fixture.Bindings().empty());
  ASSERT_EQ(read_file_content(fixture.TransferPath()), "occupied by unrelated bytes");
  return 0;
}

int test_note_link_recovery_validates_all_journals_first() {
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  ASSERT_EQ(fixture.Fault("body"), 0);
  const auto original_config = read_file_content(fixture.ConfigPath());
  MemorySaveHandle save;
  ASSERT_EQ(
      fixture.Prepare(save, "[link](target.md)", "[link](target.md)", nlohmann::json::array()),
      VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_ERR_IO);
  const auto invalid =
      utf8_to_fs_path(fixture.TransferPath()) / "00000000-0000-4000-8000-000000000001";
  ASSERT_TRUE(std::filesystem::create_directory(invalid));
  create_test_file(fs_path_to_utf8(invalid / "journal.json"), R"({"kind":"linkSave"})");
  const auto journals = snapshot_attachment_test_tree(fixture.TransferPath());
  ASSERT_EQ(fixture.Reopen(), VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED);
  ASSERT_EQ(read_file_content(fixture.ConfigPath()), original_config);
  ASSERT_TRUE(read_file_content(fixture.BodyPath()).empty());
  ASSERT_EQ(snapshot_attachment_test_tree(fixture.TransferPath()), journals);
  return 0;
}

int test_note_link_sibling_saves_merge_latest_metadata() {
  for (const bool interrupt_second : {false, true}) {
    LinkSaveFixture fixture;
    ASSERT_EQ(fixture.Init(), 0);
    ASSERT_EQ(vxcore_tag_create(fixture.Context(), fixture.Book(), "concurrent"), VXCORE_OK);
    EncryptionTestString target_buffer;
    ASSERT_EQ(
        vxcore_buffer_open(fixture.Context(), fixture.Book(), "target.md", &target_buffer.value),
        VXCORE_OK);
    const std::string source_body = "[target](target.md)\n";
    const std::string target_body = "[source](source.md)\n";
    MemorySaveHandle first, second;
    // Both jobs are admitted against the same folder before either executes.
    ASSERT_EQ(fixture.Prepare(first, source_body, source_body, nlohmann::json::array()), VXCORE_OK);
    ASSERT_EQ(fixture.Fault(interrupt_second ? "config" : ""), 0);
    ASSERT_EQ(vxcore_buffer_prepare_note_link_save(
                  fixture.Context(), target_buffer.value, target_body.data(), target_body.size(),
                  target_body.data(), target_body.size(), "[]", "[]", &second.value),
              VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_execute_save(first.value), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), fixture.buffer.value, first.value),
              VXCORE_OK);

    // Independent edits after admission must become the second journal's exact
    // before-image, including changes to its own source's non-link metadata.
    auto latest = nlohmann::json::parse(read_file_content(fixture.ConfigPath()));
    latest["metadata"]["external"] = "retained";
    for (auto &file : latest["files"]) {
      if (file["id"] == fixture.source.value) {
        file["metadata"]["color"] = "green";
        file["extraRecordField"] = true;
      } else if (file["id"] == fixture.target.value) {
        file["metadata"]["color"] = "orange";
        file["metadata"]["plugin"] = {{"untouched", true}};
        file["tags"] = nlohmann::json::array({"concurrent"});
      }
    }
    create_test_file(fixture.ConfigPath(), latest.dump(2));
    const auto expected = interrupt_second ? VXCORE_ERR_IO : VXCORE_OK;
    ASSERT_EQ(vxcore_buffer_execute_save(second.value), expected);
    ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), target_buffer.value, second.value),
              expected);
    ASSERT_EQ(fixture.Reopen(), VXCORE_OK);
    const auto persisted = nlohmann::json::parse(read_file_content(fixture.ConfigPath()));
    ASSERT_EQ(persisted.at("metadata").at("external"), "retained");
    bool found_source = false, found_target = false;
    for (const auto &file : persisted.at("files")) {
      if (file.at("id") == fixture.source.value) {
        found_source = true;
        ASSERT_EQ(file.at("metadata").at("links"), OneBinding("target.md", fixture.target.value));
        ASSERT_EQ(file.at("metadata").at("color"), "green");
        ASSERT_EQ(file.at("extraRecordField"), true);
      } else if (file.at("id") == fixture.target.value) {
        found_target = true;
        ASSERT_EQ(file.at("metadata").at("links"), OneBinding("source.md", fixture.source.value));
        ASSERT_EQ(file.at("metadata").at("color"), "orange");
        ASSERT_EQ(file.at("metadata").at("plugin").at("untouched"), true);
        ASSERT_EQ(file.at("tags"), nlohmann::json::array({"concurrent"}));
      }
    }
    ASSERT_TRUE(found_source && found_target);
    ASSERT_EQ(read_file_content(fixture.BodyPath()), source_body);
    ASSERT_EQ(read_file_content(fixture.notebook.path + "/target.md"), target_body);
  }
  return 0;
}

int test_note_link_terminal_cleanup_allows_later_saves() {
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  ASSERT_EQ(fixture.Fault("cleanup"), 0);
  const std::string first = "[first](target.md#first)\n";
  ASSERT_EQ(fixture.Save(first, first, nlohmann::json::array()), 0);
  ASSERT_FALSE(std::filesystem::is_empty(utf8_to_fs_path(fixture.TransferPath())));
  const std::string second = "[second](target.md#second)\n";
  ASSERT_EQ(fixture.Save(second, second, fixture.Bindings()), 0);
  ASSERT_EQ(fixture.Bindings(), OneBinding("target.md#second", fixture.target.value));
  ASSERT_EQ(fixture.Fault(""), 0);
  EncryptionTestString sibling;
  ASSERT_EQ(vxcore_buffer_open(fixture.Context(), fixture.Book(), "target.md", &sibling.value),
            VXCORE_OK);
  const std::string sibling_body = "[source](source.md)\n";
  MemorySaveHandle save;
  ASSERT_EQ(vxcore_buffer_prepare_note_link_save(
                fixture.Context(), sibling.value, sibling_body.data(), sibling_body.size(),
                sibling_body.data(), sibling_body.size(), "[]", "[]", &save.value),
            VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_execute_save(save.value), VXCORE_OK);
  ASSERT_EQ(vxcore_buffer_complete_save(fixture.Context(), sibling.value, save.value), VXCORE_OK);
  ASSERT_EQ(read_file_content(fixture.BodyPath()), second);
  ASSERT_EQ(read_file_content(fixture.notebook.path + "/target.md"), sibling_body);
  ASSERT_EQ(fixture.Bindings(), OneBinding("target.md#second", fixture.target.value));
  ASSERT_TRUE(std::filesystem::is_empty(utf8_to_fs_path(fixture.TransferPath())));
  return 0;
}

int test_note_link_terminal_receipt_ignores_later_paths() {
  for (const bool read_only : {false, true}) {
    LinkSaveFixture fixture;
    ASSERT_EQ(fixture.Init(), 0);
    ASSERT_EQ(fixture.Fault("cleanup"), 0);
    ASSERT_EQ(fixture.Save("[link](target.md)", "[link](target.md)", nlohmann::json::array()), 0);
    ASSERT_EQ(vxcore_buffer_close(fixture.Context(), fixture.buffer.value), VXCORE_OK);
    vxcore_string_free(fixture.buffer.value);
    fixture.buffer.value = nullptr;
    ASSERT_EQ(vxcore_node_rename(fixture.Context(), fixture.Book(), "source.md", "renamed.md"),
              VXCORE_OK);
    const auto renamed = fixture.notebook.path + "/renamed.md";
    const std::string later = "legitimate edit after a completed save\r\n";
    create_test_file(renamed, later);
    auto config = nlohmann::json::parse(read_file_content(fixture.ConfigPath()));
    config["metadata"]["later"] = "retain";
    for (auto &file : config["files"]) {
      if (file["id"] == fixture.source.value) file["metadata"]["color"] = "green";
    }
    const auto config_bytes = config.dump(2);
    create_test_file(fixture.ConfigPath(), config_bytes);
    const auto journal_before = snapshot_attachment_test_tree(fixture.TransferPath());
    ASSERT_FALSE(journal_before.empty());
    ASSERT_EQ(fixture.Reopen(read_only), VXCORE_OK);
    ASSERT_EQ(read_file_content(renamed), later);
    ASSERT_FALSE(path_exists(fixture.BodyPath()));
    ASSERT_EQ(read_file_content(fixture.ConfigPath()), config_bytes);
    ASSERT_EQ(snapshot_attachment_test_tree(fixture.TransferPath()), journal_before);
    if (read_only) ASSERT_EQ(fixture.Reopen(), VXCORE_OK);
    ASSERT_EQ(snapshot_attachment_test_tree(fixture.TransferPath()), journal_before);
    ASSERT_EQ(read_file_content(fixture.ConfigPath()), config_bytes);
    ASSERT_EQ(fixture.Fault(""), 0);
    ASSERT_EQ(fixture.SaveSibling(), 0);
    ASSERT_TRUE(std::filesystem::is_empty(utf8_to_fs_path(fixture.TransferPath())));
    ASSERT_EQ(read_file_content(renamed), later);
    ASSERT_EQ(fixture.Metadata().at("color"), "green");
    ASSERT_EQ(fixture.Bindings(), OneBinding("target.md", fixture.target.value));
    ASSERT_EQ(
        nlohmann::json::parse(read_file_content(fixture.ConfigPath())).at("metadata").at("later"),
        "retain");
  }
  return 0;
}

int test_note_link_terminal_cleanup_refuses_unowned_artifacts() {
  for (const bool changed_stage : {false, true}) {
    LinkSaveFixture fixture;
    ASSERT_EQ(fixture.Init(), 0);
    ASSERT_EQ(fixture.Fault("cleanup"), 0);
    const std::string body = "[link](target.md)";
    ASSERT_EQ(fixture.Save(body, body, nlohmann::json::array()), 0);
    const auto directory =
        std::filesystem::directory_iterator(utf8_to_fs_path(fixture.TransferPath()))->path();
    create_test_file(fs_path_to_utf8(directory / (changed_stage ? "body.new" : "foreign.bin")),
                     "not owned by the completed save");
    const auto before = snapshot_attachment_test_tree(fixture.TransferPath());
    MemorySaveHandle blocked;
    ASSERT_EQ(fixture.Prepare(blocked, "later", "later", fixture.Bindings()), VXCORE_OK);
    ASSERT_EQ(vxcore_buffer_execute_save(blocked.value), VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED);
    ASSERT_EQ(snapshot_attachment_test_tree(fixture.TransferPath()), before);
    ASSERT_EQ(fixture.Reopen(), VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED);
    ASSERT_EQ(snapshot_attachment_test_tree(fixture.TransferPath()), before);
    ASSERT_EQ(read_file_content(fixture.BodyPath()), body);
  }
  return 0;
}

int test_note_link_terminal_cleanup_io_remains_deferred() {
#ifdef _WIN32
  LinkSaveFixture fixture;
  ASSERT_EQ(fixture.Init(), 0);
  ASSERT_EQ(fixture.Fault("cleanup"), 0);
  ASSERT_EQ(fixture.Save("[link](target.md)", "[link](target.md)", nlohmann::json::array()), 0);
  const auto directory =
      std::filesystem::directory_iterator(utf8_to_fs_path(fixture.TransferPath()))->path();
  const auto journal = directory / "journal.json";
  struct JournalLock {
    HANDLE handle;
    ~JournalLock() {
      if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
  } lock{CreateFileW(journal.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                     OPEN_EXISTING, 0, nullptr)};
  ASSERT_TRUE(lock.handle != INVALID_HANDLE_VALUE);
  ASSERT_EQ(fixture.Fault(""), 0);
  ASSERT_EQ(fixture.Save("later", "later", fixture.Bindings()), 0);
  ASSERT_TRUE(std::filesystem::exists(journal));
  ASSERT_EQ(fixture.Reopen(), VXCORE_OK);
  ASSERT_TRUE(std::filesystem::exists(journal));
  ASSERT_EQ(read_file_content(fixture.BodyPath()), "later");
  ASSERT_TRUE(fixture.Bindings().empty());
  ASSERT_TRUE(CloseHandle(lock.handle));
  lock.handle = INVALID_HANDLE_VALUE;
  ASSERT_EQ(fixture.Reopen(), VXCORE_OK);
  ASSERT_TRUE(std::filesystem::exists(journal));
  ASSERT_EQ(fixture.SaveSibling(), 0);
  ASSERT_FALSE(std::filesystem::exists(journal));
#endif
  return 0;
}

int main() {
  BufferTestTempDirectory test_directory;
  ASSERT_TRUE(test_directory.valid());
  std::cout << "Running buffer tests..." << std::endl;

  vxcore_set_test_mode(1);
  vxcore_clear_test_directory();

  RUN_TEST(test_note_link_ordinary_save_and_backup_registration);
  RUN_TEST(test_note_link_exact_encoded_snapshot_undo_redo);
  RUN_TEST(test_note_link_snapshot_supersession_and_single_use);
  RUN_TEST(test_note_link_save_foreign_preconditions);
  RUN_TEST(test_note_link_journal_failures_and_restart_recovery);
  RUN_TEST(test_note_link_recovery_refuses_foreign_bytes);
  RUN_TEST(test_note_link_readonly_and_real_journal_obstruction);
  RUN_TEST(test_note_link_recovery_validates_all_journals_first);
  RUN_TEST(test_note_link_sibling_saves_merge_latest_metadata);
  RUN_TEST(test_note_link_terminal_cleanup_allows_later_saves);
  RUN_TEST(test_note_link_terminal_receipt_ignores_later_paths);
  RUN_TEST(test_note_link_terminal_cleanup_refuses_unowned_artifacts);
  RUN_TEST(test_note_link_terminal_cleanup_io_remains_deferred);
  RUN_TEST(test_attachment_metadata_failures_preserve_bytes_and_disk_truth);
  RUN_TEST(test_reconfiguration_refuses_unregistered_index_conflicts);

  RUN_TEST(test_memory_buffer_body_and_failures);
  RUN_TEST(test_memory_buffer_scratch_read_only_and_resources);
  RUN_TEST(test_memory_buffer_open_failures_and_ownership);
  RUN_TEST(test_memory_buffer_prepared_save_transitions);
  RUN_TEST(test_memory_buffer_prepared_save_lifetime);
  RUN_TEST(test_memory_buffer_session_preserves_live_workspace);
  RUN_TEST(test_prepared_save_rejects_file_and_encrypted_buffers);

  RUN_TEST(test_buffer_open_close);
  RUN_TEST(test_buffer_get);
  RUN_TEST(test_buffer_list);
  RUN_TEST(test_buffer_content_raw);
  RUN_TEST(test_buffer_content_json);
  RUN_TEST(test_buffer_check_external_changes_unloaded);
  RUN_TEST(test_buffer_mtime_no_jitter);
  RUN_TEST(test_buffer_save_reload);
  RUN_TEST(test_buffer_deduplication);
  RUN_TEST(test_buffer_external_file);
  RUN_TEST(test_buffer_state);
  RUN_TEST(test_buffer_check_external_changes);
  RUN_TEST(test_buffer_external_change_content_aware);
  RUN_TEST(test_buffer_is_modified);
  RUN_TEST(test_buffer_get_revision);

  // Read-only line-ending override facts and atomic policy publication.
  RUN_TEST(test_buffer_line_ending_bundled_metadata);
  RUN_TEST(test_buffer_line_ending_config_publication);
  RUN_TEST(test_buffer_line_ending_git_precedence);
  RUN_TEST(test_buffer_line_ending_git_refresh_and_index);
  RUN_TEST(test_buffer_line_ending_git_global_and_system);
  RUN_TEST(test_buffer_line_ending_git_nearest_root);
  RUN_TEST(test_buffer_line_ending_gitfile_and_alias);
  RUN_TEST(test_buffer_line_ending_query_contract);
  RUN_TEST(test_buffer_line_ending_encrypted_notebook);

  // Buffer Backup Tests
  RUN_TEST(test_buffer_write_backup);
  RUN_TEST(test_buffer_has_backup);
  RUN_TEST(test_buffer_recover_backup);
  RUN_TEST(test_buffer_discard_backup);
  RUN_TEST(test_buffer_get_backup_path);
  RUN_TEST(test_buffer_backup_path_non_ascii);
  RUN_TEST(test_buffer_backup_no_content);
  RUN_TEST(test_buffer_recover_no_backup);
  RUN_TEST(test_buffer_discard_no_backup);
  RUN_TEST(test_buffer_backup_format);
  RUN_TEST(test_buffer_backup_overwrite);
  RUN_TEST(test_buffer_backup_cleanup_on_save);
  RUN_TEST(test_buffer_backup_cleanup_on_close);

  RUN_TEST(test_buffer_notebook_close);
  RUN_TEST(test_buffer_lazy_loading);
  RUN_TEST(test_buffer_persistence);

  // Buffer Asset Tests (Filesystem Only)
  RUN_TEST(test_buffer_insert_asset_raw);
  RUN_TEST(test_buffer_insert_asset_raw_raw_notebook);
  RUN_TEST(test_buffer_attachments_raw_notebook_unsupported);
  RUN_TEST(test_buffer_asset_surface_raw_notebook);
  RUN_TEST(test_buffer_insert_asset);
  RUN_TEST(test_buffer_delete_asset);
  RUN_TEST(test_buffer_get_assets_folder);

  // Buffer Attachment Tests (Filesystem + Metadata)
  RUN_TEST(test_buffer_insert_attachment);
  RUN_TEST(test_buffer_delete_attachment);
  RUN_TEST(test_buffer_rename_attachment);
  RUN_TEST(test_buffer_legacy_attachment_metadata);
  RUN_TEST(test_buffer_list_attachments);
  RUN_TEST(test_buffer_list_unindexed_attachments);
  RUN_TEST(test_buffer_list_unindexed_attachments_errors);
  RUN_TEST(test_buffer_list_unindexed_attachments_external_unsupported);
  RUN_TEST(test_buffer_get_attachments_folder);

  // External File Asset Tests
  RUN_TEST(test_buffer_external_asset);
  RUN_TEST(test_buffer_asset_unique_name);

  // Buffer Path Update on Rename Tests
  RUN_TEST(test_buffer_rename_file_updates_path);
  RUN_TEST(test_buffer_rename_folder_updates_paths);
  RUN_TEST(test_buffer_rename_no_affect_other_buffers);
  RUN_TEST(test_buffer_rename_provider_functional);

  // Buffer Path Update on Move Tests
  RUN_TEST(test_buffer_move_file_updates_path);
  RUN_TEST(test_buffer_move_folder_updates_paths);
  RUN_TEST(test_buffer_move_no_affect_other_buffers);
  RUN_TEST(test_buffer_move_provider_functional);

  // Buffer Resource Base Path Tests
  RUN_TEST(test_buffer_get_resource_base_path);
  RUN_TEST(test_buffer_get_resource_base_path_subfolder);
  RUN_TEST(test_buffer_get_resource_base_path_external);

  // Buffer Auto-Resolve Tests
  RUN_TEST(test_buffer_open_auto_resolve_notebook);
  RUN_TEST(test_buffer_open_auto_resolve_dedup);
  RUN_TEST(test_buffer_open_auto_resolve_not_in_notebook);
  RUN_TEST(test_buffer_open_auto_resolve_unindexed_file);
  RUN_TEST(test_buffer_open_by_node_id);

  // Virtual Buffer Tests
  RUN_TEST(test_virtual_buffer_open);
  RUN_TEST(test_virtual_buffer_save_noop);
  RUN_TEST(test_virtual_buffer_content_empty);
  RUN_TEST(test_virtual_buffer_state_normal);
  RUN_TEST(test_virtual_buffer_close);
  RUN_TEST(test_virtual_buffer_dedup);
  RUN_TEST(test_virtual_buffer_not_in_session);
  RUN_TEST(test_virtual_buffer_rejected_by_regular_open);

  // Notebook encryption key APIs and the ordinary-buffer independence boundary.
  RUN_TEST(test_encryption_rejects_invalid_initialization_marker);
  RUN_TEST(test_encryption_existing_key_reconciliation_is_explicit);
  RUN_TEST(test_encryption_cached_unlock_keeps_legacy_marker_unknown);
  RUN_TEST(test_encryption_setup_ignores_unrelated_folder_corruption);
  RUN_TEST(test_encryption_rejects_local_and_indexed_identity_collisions);
  RUN_TEST(test_encryption_missing_key_candidate_and_runtime_guards);
  RUN_TEST(test_encryption_prepare_abandon);
  RUN_TEST(test_encryption_commit_and_existing_key);
  RUN_TEST(test_encryption_setup_context_ownership);
  RUN_TEST(test_encryption_read_only_transitions);
  RUN_TEST(test_encryption_failed_unlock_preserves_state);
  RUN_TEST(test_encryption_rejects_malformed_key_files);
  RUN_TEST(test_encryption_notebook_copy_portability);
  RUN_TEST(test_plaintext_buffer_independent_of_key_file);
  RUN_TEST(test_buffer_hidden_encryption_magic_fails_closed);
  RUN_TEST(test_encryption_status_rejects_malformed_candidates);
  RUN_TEST(test_self_contained_snapshot_schema);
  RUN_TEST(test_sync_reconfiguration_preserves_trusted_root_boundary);
  RUN_TEST(test_legacy_note_and_backup_migration);
  RUN_TEST(test_legacy_migration_rejects_unsafe_boundaries);
  RUN_TEST(test_encryption_note_through_aliased_parent);
  RUN_TEST(test_protected_move_ignores_unrelated_broken_subfolder);
  RUN_TEST(test_protected_move_rejects_destination_id_collision);
  RUN_TEST(test_protected_move_rejects_unrelated_sibling_id_collision);
  RUN_TEST(test_protected_move_missing_dest_ancestor_fails_cleanly);
  RUN_TEST(test_encryption_rejects_links_within_notebook);
  RUN_TEST(test_encryption_create_note_transaction);
  RUN_TEST(test_encryption_with_empty_sync_directory);
  RUN_TEST(test_webdav_encryption_state_survives_unregister_and_restart);
  RUN_TEST(test_encryption_sync_state_error_is_distinct);
  RUN_TEST(test_key_conflict_blocks_cached_protected_body);
  RUN_TEST(test_encryption_protect_body_only);
  RUN_TEST(test_encryption_protect_configured_editors);
  RUN_TEST(test_encryption_unprotect_body_only);
  RUN_TEST(test_encryption_unprotect_persisted_and_empty_body);
  RUN_TEST(test_encryption_unprotect_rejects_unsafe_conversion);
  RUN_TEST(test_encryption_unprotect_conflicts_and_backups);
  RUN_TEST(test_encryption_unprotect_recovery);
  RUN_TEST(test_encryption_unprotect_recovery_rejects_changed_inputs);
  RUN_TEST(test_encrypted_note_plaintext_assets);
  RUN_TEST(test_encryption_manifest_compatibility);
  RUN_TEST(test_encryption_note_and_backup_tamper);
  RUN_TEST(test_encrypted_folder_transfer_mixed_contexts);
  RUN_TEST(test_encrypted_note_transfer_plaintext_assets);

  std::cout << "All buffer tests passed!" << std::endl;
  return 0;
}
