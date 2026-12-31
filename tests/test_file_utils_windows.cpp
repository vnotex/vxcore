#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "test_reparse_utils.h"
#include "test_utils.h"

namespace file_utils_test {
enum class Fault {
  None,
  // FileIdInfo unsupported/zero while BY_HANDLE_FILE_INFORMATION is valid (Samba/FAT32/exFAT).
  FileIdInfoNotSupported,
  FileIdInfoInvalidParam,
  FileIdInfoInvalidFunc,
  FileIdInfoZeroVolume,
  FileIdInfoZeroFileId,
  // Real FileIdInfo failure that must NEVER fall back.
  FileIdInfoAccessDenied,
  // Both FileIdInfo and BY_HANDLE_FILE_INFORMATION lack IDs (zero-ID shared-folder driver).
  AllZeroVolume,
  AllZeroFileId,
  ZeroLinks,
  BasicInfoFailure,
};
Fault fault = Fault::None;

BOOL WINAPI FileInformation(HANDLE handle, BY_HANDLE_FILE_INFORMATION *info) {
  const BOOL ok = ::GetFileInformationByHandle(handle, info);
  if (!ok) return ok;
  if (fault == Fault::BasicInfoFailure) {
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  if (fault == Fault::AllZeroVolume) info->dwVolumeSerialNumber = 0;
  if (fault == Fault::AllZeroFileId) {
    info->nFileIndexHigh = 0;
    info->nFileIndexLow = 0;
  }
  if (fault == Fault::ZeroLinks) info->nNumberOfLinks = 0;
  return ok;
}

BOOL WINAPI FileInformationEx(HANDLE handle, FILE_INFO_BY_HANDLE_CLASS kind, void *data,
                              DWORD size) {
  if (kind == FileIdInfo) {
    if (fault == Fault::FileIdInfoNotSupported) {
      SetLastError(ERROR_NOT_SUPPORTED);
      return FALSE;
    }
    if (fault == Fault::FileIdInfoInvalidParam) {
      SetLastError(ERROR_INVALID_PARAMETER);
      return FALSE;
    }
    if (fault == Fault::FileIdInfoInvalidFunc) {
      SetLastError(ERROR_INVALID_FUNCTION);
      return FALSE;
    }
    if (fault == Fault::FileIdInfoAccessDenied) {
      SetLastError(ERROR_ACCESS_DENIED);
      return FALSE;
    }
  }
  const BOOL ok = ::GetFileInformationByHandleEx(handle, kind, data, size);
  if (ok && kind == FileIdInfo) {
    auto *id = static_cast<FILE_ID_INFO *>(data);
    if (fault == Fault::FileIdInfoZeroVolume || fault == Fault::AllZeroVolume) {
      id->VolumeSerialNumber = 0;
    }
    if (fault == Fault::FileIdInfoZeroFileId || fault == Fault::AllZeroFileId) {
      std::memset(id->FileId.Identifier, 0, sizeof(id->FileId.Identifier));
    }
  }
  return ok;
}

struct ScopedFault {
  explicit ScopedFault(Fault value) { fault = value; }
  ~ScopedFault() { fault = Fault::None; }
};
}  // namespace file_utils_test

// Compile the production implementation once with test-local Win32 capability faults.
// Real opens, file writes, flushes, renames and handle closes remain unmodified.
#define GetFileInformationByHandle file_utils_test::FileInformation
#define GetFileInformationByHandleEx file_utils_test::FileInformationEx
#include "utils/file_utils.cpp"
#undef GetFileInformationByHandleEx
#undef GetFileInformationByHandle

namespace {
namespace fs = std::filesystem;
using file_utils_test::Fault;
using file_utils_test::ScopedFault;

struct Fixture {
  fs::path directory = vxcore::PathFromUtf8(
      get_test_path("file_utils_windows_" + std::to_string(GetCurrentProcessId())));
  Fixture() { fs::create_directories(directory); }
  ~Fixture() {
    std::error_code ec;
    fs::remove_all(directory, ec);
  }
};

std::string ReadBytes(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int test_legacy_file_identity_fallback() {
  Fixture fixture;
  const std::string bytes("samba-note\r\n");
  for (const auto fault :
       {Fault::FileIdInfoNotSupported, Fault::FileIdInfoInvalidParam, Fault::FileIdInfoInvalidFunc,
        Fault::FileIdInfoZeroVolume, Fault::FileIdInfoZeroFileId}) {
    const auto directory =
        fixture.directory / ("legacy_" + std::to_string(static_cast<int>(fault)));
    ASSERT_TRUE(fs::create_directory(directory));
    ScopedFault injected(fault);

    const auto dir_probe = vxcore::ProbeFileIdentity(directory);
    ASSERT_TRUE(dir_probe.status == vxcore::FileIdentityProbeStatus::kOk);
    ASSERT_FALSE(dir_probe.rename_stable);
    ASSERT_TRUE(dir_probe.directory);
    ASSERT_NE(dir_probe.identity.device, 0u);
    // GetFileIdentity (both kDefault and kPrivate) requires rename-stable 128-bit FileIdInfo.
    vxcore::FileIdentity dir_default, dir_private;
    ASSERT_NE(vxcore::GetFileIdentity(directory, dir_default), VXCORE_OK);
    ASSERT_NE(vxcore::GetFileIdentity(directory, dir_private, vxcore::FileAccess::kPrivate),
              VXCORE_OK);
    ASSERT_NE(vxcore::FlushDirectory(directory, vxcore::FileAccess::kPrivate), VXCORE_OK);
    ASSERT_EQ(vxcore::FlushDirectory(directory), VXCORE_OK);

    const auto note = directory / "note.md";
    vxcore::FileIdentity owned;
    bool published = false;
    {
      vxcore::AtomicFileWriter writer(note);
      ASSERT_EQ(writer.Open(), VXCORE_OK);
      ASSERT_EQ(writer.Write(bytes.data(), bytes.size()), VXCORE_OK);
      ASSERT_EQ(writer.CommitNoReplace(&owned, &published), VXCORE_OK);
    }
    ASSERT_TRUE(published);
    // Legacy BY_HANDLE_FILE_INFORMATION IDs are not rename-stable on FAT, so
    // CommitNoReplace does not report rename-stable ownership in |owned|.
    ASSERT_EQ(owned.device, 0u);
    const auto note_probe = vxcore::ProbeFileIdentity(note);
    ASSERT_TRUE(note_probe.status == vxcore::FileIdentityProbeStatus::kOk);
    ASSERT_FALSE(note_probe.rename_stable);
    ASSERT_FALSE(note_probe.directory);
    ASSERT_EQ(ReadBytes(note), bytes);
  }

  // Non-capability FileIdInfo failures (e.g. ERROR_ACCESS_DENIED) must fail closed.
  {
    const auto directory = fixture.directory / "access_denied";
    ASSERT_TRUE(fs::create_directory(directory));
    ScopedFault injected(Fault::FileIdInfoAccessDenied);
    vxcore::FileIdentity id;
    ASSERT_NE(vxcore::GetFileIdentity(directory, id), VXCORE_OK);
    ASSERT_NE(vxcore::GetFileIdentity(directory, id, vxcore::FileAccess::kPrivate), VXCORE_OK);
    const auto probe = vxcore::ProbeFileIdentity(directory);
    ASSERT_TRUE(probe.status == vxcore::FileIdentityProbeStatus::kError);
    ASSERT_NE(vxcore::FlushDirectory(directory), VXCORE_OK);
    const auto note = directory / "denied.md";
    vxcore::FileIdentity owned;
    bool published = false;
    {
      vxcore::AtomicFileWriter writer(note);
      ASSERT_EQ(writer.Open(), VXCORE_OK);
      ASSERT_NE(writer.CommitNoReplace(&owned, &published), VXCORE_OK);
    }
    ASSERT_FALSE(published);
    ASSERT_FALSE(fs::exists(note));
  }
  return 0;
}

int test_publication_without_file_identity() {
  Fixture fixture;
  const std::string bytes("image\0\xff\r\n", 9);
  const std::string replacement = "must not overwrite";
  for (const auto fault : {Fault::AllZeroVolume, Fault::AllZeroFileId, Fault::ZeroLinks}) {
    const auto directory = fixture.directory / std::to_string(static_cast<int>(fault));
    ASSERT_TRUE(fs::create_directory(directory));
    ScopedFault injected(fault);
    // These controls prove the fault is active and strict identity remains fail-closed.
    vxcore::FileIdentity identity;
    ASSERT_NE(vxcore::GetFileIdentity(directory, identity), VXCORE_OK);
    ASSERT_NE(vxcore::FlushDirectory(directory, vxcore::FileAccess::kPrivate), VXCORE_OK);
    const auto dir_probe = vxcore::ProbeFileIdentity(directory);
    ASSERT_TRUE(dir_probe.status == vxcore::FileIdentityProbeStatus::kUnavailable);
    ASSERT_TRUE(dir_probe.directory);
    const auto private_probe = vxcore::ProbeFileIdentity(directory, vxcore::FileAccess::kPrivate);
    ASSERT_TRUE(private_probe.status == vxcore::FileIdentityProbeStatus::kError);

    const auto asset = directory / "image.jpg";
    vxcore::FileIdentity owned;
    bool published = false;
    {
      vxcore::AtomicFileWriter writer(asset);
      ASSERT_EQ(writer.Open(), VXCORE_OK);
      ASSERT_EQ(writer.Write(bytes.data(), bytes.size()), VXCORE_OK);
      ASSERT_EQ(writer.CommitNoReplace(&owned, &published), VXCORE_OK);
    }
    ASSERT_TRUE(published);
    ASSERT_EQ(owned.device, 0u);
    ASSERT_EQ(ReadBytes(asset), bytes);
    ASSERT_EQ(vxcore::FlushDirectory(directory / ""), VXCORE_OK);
    {
      vxcore::AtomicFileWriter loser(asset);
      bool loser_published = true;
      ASSERT_EQ(loser.Open(), VXCORE_OK);
      ASSERT_EQ(loser.Write(replacement.data(), replacement.size()), VXCORE_OK);
      ASSERT_NE(loser.CommitNoReplace(nullptr, &loser_published), VXCORE_OK);
      ASSERT_FALSE(loser_published);
    }
    ASSERT_EQ(ReadBytes(asset), bytes);
    ASSERT_EQ(std::distance(fs::directory_iterator(directory), fs::directory_iterator()), 1);

    // Removing and replacing an unverified staged sibling with an equal-sized
    // ordinary file must not delete the replacement on writer destruction.
    const auto replaced_target = directory / "replaced_target.md";
    fs::path displaced_temp;
    {
      vxcore::AtomicFileWriter writer(replaced_target);
      ASSERT_EQ(writer.Open(), VXCORE_OK);
      ASSERT_EQ(writer.Write("abc", 3), VXCORE_OK);
      displaced_temp = writer.StagedPath();
      ASSERT_EQ(vxcore::WriteFileAtomic(replaced_target, "occupied"), VXCORE_OK);
      bool replaced_published = true;
      ASSERT_NE(writer.CommitNoReplace(&owned, &replaced_published), VXCORE_OK);
      ASSERT_FALSE(replaced_published);
      ASSERT_TRUE(fs::remove(displaced_temp));
      std::ofstream replacement_file(displaced_temp, std::ios::binary | std::ios::trunc);
      replacement_file.write("xyz", 3);
    }
    ASSERT_TRUE(fs::exists(displaced_temp));
    ASSERT_EQ(ReadBytes(displaced_temp), "xyz");
    fs::remove(displaced_temp);
    fs::remove(replaced_target);
  }
  return 0;
}

int test_directory_validation_failures() {
  Fixture fixture;
  const auto file = fixture.directory / "ordinary.bin";
  const std::string bytes = "keep published bytes";
  ASSERT_EQ(vxcore::WriteFileAtomic(file, bytes), VXCORE_OK);
  ASSERT_EQ(vxcore::FlushDirectory({}), VXCORE_ERR_INVALID_PARAM);
  auto invalid = fixture.directory.native();
  invalid.push_back(L'\0');
  invalid += L"hidden-suffix";
  ASSERT_EQ(vxcore::FlushDirectory(fs::path(invalid)), VXCORE_ERR_INVALID_PARAM);
  ASSERT_NE(vxcore::FlushDirectory(file), VXCORE_OK);
  ASSERT_NE(vxcore::FlushDirectory(fixture.directory / "missing"), VXCORE_OK);
  ASSERT_EQ(vxcore::FlushDirectory(fixture.directory.root_path()), VXCORE_OK);

  const auto junction = fixture.directory / "junction";
  ASSERT_TRUE(vxcore_test::create_junction(vxcore::PathToUtf8(fixture.directory),
                                           vxcore::PathToUtf8(junction)));
  const auto junction_result = vxcore::FlushDirectory(junction);
  const auto trailing_result = vxcore::FlushDirectory(junction / "");
  vxcore_test::remove_reparse_dir(vxcore::PathToUtf8(junction));
  ASSERT_NE(junction_result, VXCORE_OK);
  ASSERT_NE(trailing_result, VXCORE_OK);

  ScopedFault injected(Fault::BasicInfoFailure);
  ASSERT_NE(vxcore::FlushDirectory(fixture.directory), VXCORE_OK);
  const auto published = fixture.directory / "published.bin";
  bool did_publish = false;
  {
    vxcore::AtomicFileWriter writer(published);
    ASSERT_EQ(writer.Open(), VXCORE_OK);
    ASSERT_EQ(writer.Write(bytes.data(), bytes.size()), VXCORE_OK);
    ASSERT_NE(writer.CommitNoReplace(nullptr, &did_publish), VXCORE_OK);
  }
  ASSERT_TRUE(did_publish);
  ASSERT_EQ(ReadBytes(published), bytes);
  return 0;
}
}  // namespace

int main() {
  RUN_TEST(test_legacy_file_identity_fallback);
  RUN_TEST(test_publication_without_file_identity);
  RUN_TEST(test_directory_validation_failures);
  std::cout << "Windows file publication capability tests passed\n";
  return 0;
}
