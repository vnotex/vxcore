#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "test_utils.h"
#include "vxcore/vxcore.h"
#include "vxcore/vxcore_log.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// Match test_buffer's process-private profile: never clear a shared test root.
class BufferTestTempDirectory {
 public:
  BufferTestTempDirectory() {
    static const auto parent = fs::temp_directory_path();
    const auto stamp = Clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
      path_ = parent / ("vxcore_read_" + std::to_string(stamp) + "_" + std::to_string(attempt));
      std::error_code ec;
      if (fs::create_directory(path_, ec)) {
        owns_path_ = true;
        break;
      }
      if (ec) return;
    }
    if (!owns_path_) return;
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
      fs::remove_all(path_, ec);
    }
  }

  bool valid() const { return valid_; }
  const fs::path &path() const { return path_; }

 private:
  fs::path path_;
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

struct OwnedString {
  char *value = nullptr;
  ~OwnedString() { vxcore_string_free(value); }
};

struct Fixture {
  fs::path root;
  fs::path path;
  VxCoreContextHandle context = nullptr;
  OwnedString notebook;
  OwnedString file;
  OwnedString buffer;

  ~Fixture() { vxcore_context_destroy(context); }

  int Initialize(const fs::path &parent, const std::string &body, bool bundled = false) {
    static unsigned sequence = 0;
    root = parent / ("data_" + std::to_string(++sequence));
    path = root / utf8_to_fs_path("private-笔记-é.md");
    ASSERT_EQ(vxcore_context_create(nullptr, &context), VXCORE_OK);
    if (bundled) {
      ASSERT_EQ(vxcore_notebook_create(context, fs_path_to_utf8(root).c_str(),
                                       "{\"name\":\"private timing fixture\"}",
                                       VXCORE_NOTEBOOK_BUNDLED, &notebook.value),
                VXCORE_OK);
      ASSERT_EQ(vxcore_file_create(context, notebook.value, ".", "private-笔记-é.md", &file.value),
                VXCORE_OK);
    } else {
      ASSERT_TRUE(fs::create_directory(root));
    }
    write_file(fs_path_to_utf8(path), body);
    ASSERT_EQ(vxcore_buffer_open(
                  context, notebook.value,
                  (bundled ? std::string("private-笔记-é.md") : fs_path_to_utf8(path)).c_str(),
                  &buffer.value),
              VXCORE_OK);
    return 0;
  }
};

int FileDescriptor(FILE *file) {
#ifdef _WIN32
  return _fileno(file);
#else
  return fileno(file);
#endif
}

int DuplicateDescriptor(int descriptor) {
#ifdef _WIN32
  return _dup(descriptor);
#else
  return dup(descriptor);
#endif
}

int ReplaceDescriptor(int source, int destination) {
#ifdef _WIN32
  return _dup2(source, destination);
#else
  return dup2(source, destination);
#endif
}

void CloseDescriptor(int descriptor) {
#ifdef _WIN32
  _close(descriptor);
#else
  close(descriptor);
#endif
}

class StderrCapture {
 public:
  explicit StderrCapture(const fs::path &root) {
    static unsigned sequence = 0;
    path_ = root / ("stderr_" + std::to_string(++sequence));
#ifdef _WIN32
    file_ = _wfopen(path_.c_str(), L"w+b");
#else
    file_ = std::fopen(path_.c_str(), "w+b");
#endif
    if (!file_) throw std::runtime_error("Cannot create stderr capture");
    std::fflush(stderr);
    saved_ = DuplicateDescriptor(FileDescriptor(stderr));
    if (saved_ < 0 || ReplaceDescriptor(FileDescriptor(file_), FileDescriptor(stderr)) < 0) {
      if (saved_ >= 0) CloseDescriptor(saved_);
      std::fclose(file_);
      throw std::runtime_error("Cannot redirect stderr");
    }
  }

  ~StderrCapture() {
    Restore();
    std::fclose(file_);
    std::error_code ec;
    fs::remove(path_, ec);
  }

  std::string Finish() {
    Restore();
    std::ifstream input(path_, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read stderr capture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  }

 private:
  void Restore() {
    if (saved_ < 0) return;
    std::fflush(stderr);
    ReplaceDescriptor(saved_, FileDescriptor(stderr));
    CloseDescriptor(saved_);
    saved_ = -1;
  }

  fs::path path_;
  FILE *file_ = nullptr;
  int saved_ = -1;
};

// Installed once in this standalone process; restore its original default handler.
class LogHandler {
 public:
  LogHandler() { vxcore_log_set_handler(Callback, this); }
  ~LogHandler() { vxcore_log_set_handler(nullptr, nullptr); }

  bool delay = false;
  unsigned calls = 0;
  double elapsed_ms = 0;

 private:
  static void Callback(VxCoreLogLevel level, const char *, int, const char *message, void *data) {
    auto &self = *static_cast<LogHandler *>(data);
    if (!self.delay || level != VXCORE_LOG_LEVEL_DEBUG || !message ||
        std::strncmp(message, "Loaded buffer content", 21) != 0)
      return;
    const auto begin = Clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
    self.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    ++self.calls;
  }
};

struct DebugLogging {
  explicit DebugLogging(LogHandler &handler) : handler(handler) {
    handler.delay = true;
    vxcore_log_set_level(VXCORE_LOG_LEVEL_DEBUG);
  }
  ~DebugLogging() {
    vxcore_log_set_level(VXCORE_LOG_LEVEL_INFO);
    handler.delay = false;
  }
  LogHandler &handler;
};

const std::set<std::string> kStages = {"lookup_ms",   "resolve_ms",  "protected_load_ms", "load_ms",
                                       "provider_ms", "path_ms",     "exists_ms",         "open_ms",
                                       "size_ms",     "resize_ms",   "seek_ms",           "read_ms",
                                       "close_ms",    "classify_ms", "mtime_ms",          "hash_ms",
                                       "publish_ms",  "logger_ms",   "expose_ms"};

struct Record {
  std::string line;
  std::map<std::string, std::string> fields;
  bool Has(const char *key) const { return fields.count(key) != 0; }
  const std::string &Value(const char *key) const { return fields.at(key); }
};

bool Digits(const std::string &value) {
  return !value.empty() && value.find_first_not_of("0123456789") == std::string::npos;
}

std::vector<Record> ParseRecords(const std::string &output) {
  std::vector<Record> records;
  std::istringstream lines(output);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.find("[bufferread]") == std::string::npos) continue;
    if (lines.eof()) throw std::runtime_error("Unterminated timing record");
    Record record;
    record.line = line;
    std::istringstream tokens(line);
    std::string token;
    tokens >> token;
    if (token != "[bufferread]") throw std::runtime_error("Incomplete timing prefix");
    while (tokens >> token) {
      const auto equal = token.find('=');
      if (equal == std::string::npos) throw std::runtime_error("Malformed timing field");
      const auto key = token.substr(0, equal);
      const auto value = token.substr(equal + 1);
      const bool timing = key == "total_ms" || kStages.count(key) != 0;
      bool valid = false;
      if (timing) {
        const auto dot = value.find('.');
        valid = dot != std::string::npos && Digits(value.substr(0, dot)) &&
                value.size() - dot - 1 == 3 && Digits(value.substr(dot + 1));
      } else if (key == "read" || key == "thread" || key == "bytes") {
        valid = Digits(value);
      } else if (key == "result") {
        valid = Digits(value) || (value.size() > 1 && value[0] == '-' && Digits(value.substr(1)));
      } else if (key == "cached" || key == "protected") {
        valid = value == "-1" || value == "0" || value == "1";
      }
      // An exhaustive numeric schema also rejects any path, body or hash field.
      if (!valid || !record.fields.emplace(key, value).second)
        throw std::runtime_error("Unexpected or interleaved timing field");
    }
    for (const auto *required : {"read", "thread", "result", "cached", "protected", "total_ms"}) {
      if (!record.Has(required)) throw std::runtime_error("Incomplete timing record");
    }
    records.push_back(std::move(record));
  }
  return records;
}

struct ReadResult {
  VxCoreError error = VXCORE_ERR_UNKNOWN;
  const void *data = nullptr;
  size_t size = 0;
  std::vector<Record> records;
};

ReadResult Read(Fixture &fixture, const fs::path &root, const char *id = nullptr) {
  StderrCapture capture(root);
  ReadResult result;
  result.data = &fixture;
  result.size = 37;
  result.error = vxcore_buffer_get_content_raw(fixture.context, id ? id : fixture.buffer.value,
                                               &result.data, &result.size);
  result.records = ParseRecords(capture.Finish());
  return result;
}

int CheckRecord(const ReadResult &read, bool enabled, int cached, int protected_content) {
  ASSERT_EQ(read.records.size(), enabled ? 1u : 0u);
  if (!enabled) return 0;
  const auto &record = read.records.front();
  ASSERT_EQ(record.Value("result"), std::to_string(read.error));
  ASSERT_EQ(record.Value("cached"), std::to_string(cached));
  ASSERT_EQ(record.Value("protected"), std::to_string(protected_content));
  ASSERT_EQ(record.Has("bytes"), read.error == VXCORE_OK && protected_content == 0);
  if (record.Has("bytes")) ASSERT_EQ(record.Value("bytes"), std::to_string(read.size));
  return 0;
}

int CheckBytes(const ReadResult &read, const std::string &body) {
  ASSERT_EQ(read.error, VXCORE_OK);
  ASSERT_EQ(read.size, body.size());
  ASSERT_TRUE(body.empty() || (read.data && std::memcmp(read.data, body.data(), body.size()) == 0));
  return 0;
}

int CheckFresh(const Record &record, bool bundled) {
  for (const auto *phase :
       {"lookup_ms", "resolve_ms", "load_ms", "provider_ms", "path_ms", "exists_ms", "open_ms",
        "size_ms", "resize_ms", "seek_ms", "read_ms", "close_ms", "classify_ms", "mtime_ms",
        "publish_ms", "logger_ms", "expose_ms"}) {
    ASSERT_TRUE(record.Has(phase));
  }
  ASSERT_EQ(record.Has("hash_ms"), bundled);
  ASSERT_FALSE(record.Has("protected_load_ms"));
  return 0;
}

int CheckCached(const Record &record) {
  for (const auto &phase : kStages) {
    ASSERT_EQ(record.fields.count(phase), phase == "lookup_ms" || phase == "expose_ms" ? 1u : 0u);
  }
  return 0;
}

int CheckPrivacy(const Record &record, const Fixture &fixture, const std::string &secret) {
  for (const auto &value :
       {fs_path_to_utf8(fixture.path), fs_path_to_utf8(fixture.root),
        std::string("private-笔记-é.md"), std::string(fixture.buffer.value), secret,
        std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")}) {
    ASSERT_TRUE(value.empty() || record.line.find(value) == std::string::npos);
  }
  return 0;
}

int TestFreshAndCached(const fs::path &root, bool enabled) {
  const std::string binary =
      std::string("private body: 你好 café\r\n") + std::string("\0\xff\x80", 3);
  for (const auto &body : {binary, std::string()}) {
    Fixture fixture;
    ASSERT_EQ(fixture.Initialize(root, body), 0);
    const auto fresh = Read(fixture, root);
    ASSERT_EQ(CheckBytes(fresh, body), 0);
    ASSERT_EQ(CheckRecord(fresh, enabled, 0, 0), 0);
    const auto cached = Read(fixture, root);
    ASSERT_EQ(CheckBytes(cached, body), 0);
    ASSERT_TRUE(cached.data == fresh.data);
    ASSERT_EQ(CheckRecord(cached, enabled, 1, 0), 0);
    if (enabled) {
      ASSERT_EQ(CheckFresh(fresh.records.front(), false), 0);
      ASSERT_EQ(CheckCached(cached.records.front()), 0);
      ASSERT_NE(fresh.records.front().Value("read"), cached.records.front().Value("read"));
      ASSERT_EQ(CheckPrivacy(fresh.records.front(), fixture, "private body"), 0);
    }
  }
  Fixture bundled;
  ASSERT_EQ(bundled.Initialize(root, "abc", true), 0);
  const auto fresh = Read(bundled, root);
  ASSERT_EQ(CheckBytes(fresh, "abc"), 0);
  ASSERT_EQ(CheckRecord(fresh, enabled, 0, 0), 0);
  const auto cached = Read(bundled, root);
  ASSERT_EQ(CheckBytes(cached, "abc"), 0);
  ASSERT_TRUE(cached.data == fresh.data);
  ASSERT_EQ(CheckRecord(cached, enabled, 1, 0), 0);
  if (enabled) {
    ASSERT_EQ(CheckFresh(fresh.records.front(), true), 0);
    ASSERT_EQ(CheckCached(cached.records.front()), 0);
    ASSERT_EQ(CheckPrivacy(fresh.records.front(), bundled, "abc"), 0);
  }
  return 0;
}

int TestErrors(const fs::path &root, bool enabled) {
  Fixture fixture;
  ASSERT_EQ(fixture.Initialize(root, "missing private body"), 0);
  ASSERT_TRUE(fs::remove(fixture.path));
  const auto missing = Read(fixture, root);
  ASSERT_EQ(missing.error, VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(missing.data);
  ASSERT_EQ(missing.size, 0u);
  ASSERT_EQ(CheckRecord(missing, enabled, 0, 0), 0);
  if (enabled) {
    const auto &record = missing.records.front();
    ASSERT_TRUE(record.Has("exists_ms"));
    for (const auto *phase :
         {"open_ms", "size_ms", "resize_ms", "seek_ms", "read_ms", "close_ms", "classify_ms",
          "mtime_ms", "hash_ms", "publish_ms", "logger_ms", "expose_ms"}) {
      ASSERT_FALSE(record.Has(phase));
    }
    ASSERT_EQ(CheckPrivacy(record, fixture, "missing private body"), 0);
  }
  const auto unknown = Read(fixture, root, "private-unknown-buffer");
  ASSERT_EQ(unknown.error, VXCORE_ERR_BUFFER_NOT_FOUND);
  ASSERT_NULL(unknown.data);
  ASSERT_EQ(unknown.size, 0u);
  ASSERT_EQ(CheckRecord(unknown, enabled, -1, -1), 0);
  if (enabled) {
    for (const auto &phase : kStages)
      ASSERT_EQ(unknown.records.front().fields.count(phase), phase == "lookup_ms" ? 1u : 0u);
    ASSERT_TRUE(unknown.records.front().line.find("private-unknown-buffer") == std::string::npos);
  }
  // Argument validation returns before touching either caller-owned output.
  for (unsigned argument = 0; argument < 4; ++argument) {
    const void *sentinel = &fixture;
    ReadResult invalid;
    invalid.data = sentinel;
    invalid.size = 37;
    StderrCapture capture(root);
    invalid.error = vxcore_buffer_get_content_raw(
        argument == 0 ? nullptr : fixture.context, argument == 1 ? nullptr : fixture.buffer.value,
        argument == 2 ? nullptr : &invalid.data, argument == 3 ? nullptr : &invalid.size);
    invalid.records = ParseRecords(capture.Finish());
    ASSERT_EQ(invalid.error, VXCORE_ERR_NULL_POINTER);
    ASSERT_TRUE(invalid.data == sentinel);
    ASSERT_EQ(invalid.size, 37u);
    ASSERT_EQ(CheckRecord(invalid, enabled, -1, -1), 0);
    if (enabled) {
      for (const auto &phase : kStages) ASSERT_EQ(invalid.records.front().fields.count(phase), 0u);
    }
  }
  return 0;
}

int TestHiddenEncryption(const fs::path &root, bool enabled) {
  for (const auto &magic : {std::string("VNOTEE1\0", 8), std::string("VNEKEY1\0", 8)}) {
    Fixture fixture;
    ASSERT_EQ(fixture.Initialize(root, magic + "private ciphertext payload", true), 0);
    const auto rejected = Read(fixture, root);
    ASSERT_EQ(rejected.error, VXCORE_ERR_ENCRYPTION_FORMAT);
    ASSERT_NULL(rejected.data);
    ASSERT_EQ(rejected.size, 0u);
    ASSERT_EQ(CheckRecord(rejected, enabled, 0, 1), 0);
    if (enabled) {
      const auto &record = rejected.records.front();
      ASSERT_TRUE(record.Has("read_ms"));
      ASSERT_TRUE(record.Has("classify_ms"));
      ASSERT_FALSE(record.Has("bytes"));
      for (const auto *phase : {"hash_ms", "mtime_ms", "publish_ms", "logger_ms", "expose_ms"})
        ASSERT_FALSE(record.Has(phase));
      ASSERT_EQ(CheckPrivacy(record, fixture, "private ciphertext payload"), 0);
      ASSERT_TRUE(record.line.find(magic.substr(0, 7)) == std::string::npos);
    }
  }
  return 0;
}

int TestLoggerBoundary(const fs::path &root, bool enabled, LogHandler &handler) {
  Fixture fixture;
  ASSERT_EQ(fixture.Initialize(root, "logger private body"), 0);
  DebugLogging logging(handler);
  const auto fresh = Read(fixture, root);
  ASSERT_EQ(CheckBytes(fresh, "logger private body"), 0);
  ASSERT_EQ(CheckRecord(fresh, enabled, 0, 0), 0);
  ASSERT_EQ(handler.calls, 1u);
  ASSERT_TRUE(handler.elapsed_ms > 0);
  if (enabled) {
    ASSERT_EQ(CheckFresh(fresh.records.front(), false), 0);
    // Compare the callback's measured interval, not a scheduler-dependent deadline.
    ASSERT_TRUE(std::stod(fresh.records.front().Value("logger_ms")) + 0.001 >= handler.elapsed_ms);
  }
  const auto cached = Read(fixture, root);
  ASSERT_EQ(CheckBytes(cached, "logger private body"), 0);
  ASSERT_TRUE(cached.data == fresh.data);
  ASSERT_EQ(CheckRecord(cached, enabled, 1, 0), 0);
  ASSERT_EQ(handler.calls, 1u);
  if (enabled) ASSERT_EQ(CheckCached(cached.records.front()), 0);
  return 0;
}

int TestParallelContexts(const fs::path &root, bool enabled) {
  std::array<Fixture, 2> fixtures;
  const std::array<std::string, 2> bodies = {"parallel external private",
                                             "parallel bundled private"};
  // Context lifetime and all setup stay serial; only its own worker touches each
  // context during these calls. No BufferManager is shared between workers.
  for (size_t i = 0; i < fixtures.size(); ++i)
    ASSERT_EQ(fixtures[i].Initialize(root, bodies[i], i == 1), 0);
  std::array<std::array<ReadResult, 3>, 2> results;
  std::array<size_t, 2> worker_tags{};
  std::mutex mutex;
  std::condition_variable ready;
  bool start = false;
  StderrCapture capture(root);
  std::vector<std::thread> threads;
  struct JoinThreads {
    std::vector<std::thread> &threads;
    std::mutex &mutex;
    std::condition_variable &ready;
    bool &start;
    ~JoinThreads() {
      {
        std::lock_guard<std::mutex> lock(mutex);
        start = true;
      }
      ready.notify_all();
      for (auto &thread : threads)
        if (thread.joinable()) thread.join();
    }
  };
  {
    JoinThreads join{threads, mutex, ready, start};
    for (size_t i = 0; i < fixtures.size(); ++i) {
      threads.emplace_back([&, i] {
        {
          std::unique_lock<std::mutex> lock(mutex);
          ready.wait(lock, [&] { return start; });
        }
        worker_tags[i] = std::hash<std::thread::id>{}(std::this_thread::get_id());
        for (size_t call = 0; call < results[i].size(); ++call) {
          auto &result = results[i][call];
          result.error = vxcore_buffer_get_content_raw(
              fixtures[i].context,
              call == 2 ? "parallel-private-unknown" : fixtures[i].buffer.value, &result.data,
              &result.size);
        }
      });
    }
  }
  const auto records = ParseRecords(capture.Finish());
  ASSERT_EQ(records.size(), enabled ? 6u : 0u);
  std::set<std::string> read_ids;
  for (const auto &record : records) ASSERT_TRUE(read_ids.insert(record.Value("read")).second);
  for (size_t i = 0; i < fixtures.size(); ++i) {
    ASSERT_EQ(CheckBytes(results[i][0], bodies[i]), 0);
    ASSERT_EQ(CheckBytes(results[i][1], bodies[i]), 0);
    ASSERT_TRUE(results[i][0].data == results[i][1].data);
    ASSERT_EQ(results[i][2].error, VXCORE_ERR_BUFFER_NOT_FOUND);
    ASSERT_NULL(results[i][2].data);
    ASSERT_EQ(results[i][2].size, 0u);
    if (!enabled) continue;
    size_t call = 0;
    for (const auto &record : records) {
      if (record.Value("thread") != std::to_string(worker_tags[i])) continue;
      ASSERT_TRUE(call < results[i].size());
      results[i][call].records.push_back(record);
      ASSERT_EQ(CheckRecord(results[i][call], true, call == 2 ? -1 : static_cast<int>(call),
                            call == 2 ? -1 : 0),
                0);
      if (call == 0)
        ASSERT_EQ(CheckFresh(record, i == 1), 0);
      else if (call == 1)
        ASSERT_EQ(CheckCached(record), 0);
      else {
        for (const auto &phase : kStages)
          ASSERT_EQ(record.fields.count(phase), phase == "lookup_ms" ? 1u : 0u);
      }
      ASSERT_EQ(CheckPrivacy(record, fixtures[i], bodies[i]), 0);
      ++call;
    }
    ASSERT_EQ(call, 3u);
  }
  return 0;
}

int Run() {
  const char *flag = std::getenv("VXCORE_PERF_BUFFER_READ");
  ASSERT_TRUE(flag && (std::strcmp(flag, "1") == 0 || std::strcmp(flag, "0") == 0));
  const bool enabled = std::strcmp(flag, "1") == 0;
  BufferTestTempDirectory directory;
  ASSERT_TRUE(directory.valid());
  vxcore_set_test_mode(1);
  ASSERT_EQ(vxcore_log_set_level(VXCORE_LOG_LEVEL_INFO), VXCORE_OK);
  LogHandler handler;
  ASSERT_EQ(TestFreshAndCached(directory.path(), enabled), 0);
  ASSERT_EQ(TestErrors(directory.path(), enabled), 0);
  ASSERT_EQ(TestHiddenEncryption(directory.path(), enabled), 0);
  ASSERT_EQ(TestLoggerBoundary(directory.path(), enabled, handler), 0);
  ASSERT_EQ(TestParallelContexts(directory.path(), enabled), 0);
  return 0;
}
}  // namespace

int main() {
  try {
    return Run();
  } catch (const std::exception &error) {
    std::cerr << "Buffer read timing test failed: " << error.what() << '\n';
    return 1;
  }
}
