/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.

This file is part of usvfs.

usvfs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

usvfs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with usvfs. If not, see <http://www.gnu.org/licenses/>.
*/

// this file depends on so many stuff that the easiest way is to include
// pch.h from shared
#include "pch.h"

#include <test_helpers.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <set>

#include <inject.h>
#include <stringutils.h>
#include <windows_sane.h>

#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include <hookcontext.h>
#include <hooks/kernel32.h>
#include <hooks/ntdll.h>
#include <hooks/trace.h>
#include <logging.h>
#include <treegeneration.h>
#include <stringcast.h>
#include <unicodestring.h>
#include <usvfs.h>

#include <gmock/gmock-matchers.h>
#include <gtest/gtest.h>

namespace spd = spdlog;

namespace ush = usvfs::shared;

// name of a file to be created in the virtual fs. Shouldn't exist on disc but the
// directory must exist
static LPCSTR VIRTUAL_FILEA  = "C:/np.exe";
static LPCWSTR VIRTUAL_FILEW = L"C:/np.exe";

// a real file on disc that has to exist
static LPCSTR REAL_FILEA  = "C:/windows/notepad.exe";
static LPCWSTR REAL_FILEW = L"C:/windows/notepad.exe";

static LPCSTR REAL_DIRA  = "C:/windows/Logs";
static LPCWSTR REAL_DIRW = L"C:/windows/Logs";

static std::shared_ptr<spdlog::logger> logger()
{
  std::shared_ptr<spdlog::logger> result = spdlog::get("test");
  if (result.get() == nullptr) {
    result = spdlog::stdout_logger_mt("test");
  }
  return result;
}

auto defaultUsvfsParams(const char* instanceName = "usvfs_test")
{
  std::unique_ptr<usvfsParameters, decltype(&usvfsFreeParameters)> parameters{
      usvfsCreateParameters(), &usvfsFreeParameters};

  usvfsSetInstanceName(parameters.get(), instanceName);
  usvfsSetDebugMode(parameters.get(), true);
  usvfsSetLogLevel(parameters.get(), LogLevel::Debug);
  usvfsSetCrashDumpType(parameters.get(), CrashDumpsType::None);
  usvfsSetCrashDumpPath(parameters.get(), "");

  return std::move(parameters);
}

class USVFSTest : public testing::Test
{
public:
  void SetUp()
  {
    SHMLogger::create("usvfs");
    // need to initialize logging in the context of the dll
    usvfsInitLogging();
  }

  void TearDown()
  {
    std::array<char, 1024> buffer;
    while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
      std::cout << buffer.data() << std::endl;
    }
    SHMLogger::free();
  }

private:
};

class USVFSTestWithReroute : public testing::Test
{
public:
  void SetUp()
  {
    SHMLogger::create("usvfs");
    // need to initialize logging in the context of the dll
    usvfsInitLogging();

    auto params = defaultUsvfsParams();
    m_Context.reset(usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
    usvfs::RedirectionTreeContainer& tree = m_Context->redirectionTable();
    tree.addFile(
        ush::string_cast<std::string>(VIRTUAL_FILEW, ush::CodePage::UTF8).c_str(),
        usvfs::RedirectionDataLocal(REAL_FILEA));
  }

  void TearDown()
  {
    std::array<char, 1024> buffer;
    while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
      std::cout << buffer.data() << std::endl;
    }
    m_Context.reset();
    SHMLogger::free();
  }

private:
  std::unique_ptr<usvfs::HookContext> m_Context;
};

class USVFSTestAuto : public testing::Test
{
public:
  void SetUp()
  {
    auto params = defaultUsvfsParams();
    usvfsConnectVFS(params.get());
    SHMLogger::create("usvfs");
  }

  void TearDown()
  {
    usvfsDisconnectVFS();

    std::array<char, 1024> buffer;
    while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
      std::cout << buffer.data() << std::endl;
    }
    SHMLogger::free();
  }

private:
};

TEST_F(USVFSTest, CanResizeRedirectiontree)
{
  using usvfs::shared::MissingThrow;
  ASSERT_NO_THROW({
    usvfs::RedirectionTreeContainer container("treetest_shm", 1024);
    for (char i = 'a'; i <= 'z'; ++i) {
      for (char j = 'a'; j <= 'z'; ++j) {
        std::string name = std::string(R"(C:\temp\)") + i + j;
        container.addFile(name, usvfs::RedirectionDataLocal("gaga"), false);
      }
    }

    ASSERT_EQ("gaga", container->node("C:")
                          ->node("temp")
                          ->node("aa", MissingThrow)
                          ->data()
                          .linkTarget);
    ASSERT_EQ("gaga", container->node("C:")
                          ->node("temp")
                          ->node("az", MissingThrow)
                          ->data()
                          .linkTarget);
  });
}

/*
TEST_F(USVFSTest, CreateFileHookReportsCorrectErrorOnMissingFile)
{
  ASSERT_NO_THROW({
    USVFSParameters params;
    USVFSInitParameters(&params, "usvfs_test", true, LogLevel::Debug,
CrashDumpsType::None, ""); std::unique_ptr<usvfs::HookContext>
ctx(CreateHookContext(params, ::GetModuleHandle(nullptr))); HANDLE res =
usvfs::hook_CreateFileW(VIRTUAL_FILEW , GENERIC_READ , FILE_SHARE_READ |
FILE_SHARE_WRITE , nullptr , OPEN_EXISTING , FILE_ATTRIBUTE_NORMAL , nullptr);

    ASSERT_EQ(INVALID_HANDLE_VALUE, res);
    ASSERT_EQ(ERROR_FILE_NOT_FOUND, ::GetLastError());
  });
}
*/

/*
TEST_F(USVFSTestWithReroute, CreateFileHookRedirectsFile)
{
  ASSERT_NE(INVALID_HANDLE_VALUE
            , usvfs::hook_CreateFileW(VIRTUAL_FILEW
                                  , GENERIC_READ
                                  , FILE_SHARE_READ | FILE_SHARE_WRITE
                                  , nullptr
                                  , OPEN_EXISTING
                                  , FILE_ATTRIBUTE_NORMAL
                                  , nullptr));
}
*/

TEST_F(USVFSTest, GetFileAttributesHookReportsCorrectErrorOnMissingFile)
{
  ASSERT_NO_THROW({
    try {
      auto params = defaultUsvfsParams();
      std::unique_ptr<usvfs::HookContext> ctx(
          usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
      DWORD res = usvfs::hook_GetFileAttributesW(VIRTUAL_FILEW);

      ASSERT_EQ(INVALID_FILE_ATTRIBUTES, res);
      ASSERT_EQ(ERROR_FILE_NOT_FOUND, ::GetLastError());
    } catch (const std::exception& e) {
      logger()->error("Exception: {}", e.what());
      throw;
    }
  });
}

TEST_F(USVFSTest, GetFileAttributesHookRedirectsFile)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();

  tree.addFile(
      ush::string_cast<std::string>(VIRTUAL_FILEW, ush::CodePage::UTF8).c_str(),
      usvfs::RedirectionDataLocal(REAL_FILEA));

  ASSERT_EQ(::GetFileAttributesW(REAL_FILEW),
            usvfs::hook_GetFileAttributesW(VIRTUAL_FILEW));
}
/*
TEST_F(USVFSTest, GetFullPathNameOnRegularCurrentDirectory)
{
  USVFSParameters params;
  USVFSInitParameters(&params, "usvfs_test", true, LogLevel::Debug,
CrashDumpsType::None, ""); std::unique_ptr<usvfs::HookContext>
ctx(CreateHookContext(params, ::GetModuleHandle(nullptr)));

  std::wstring expected = winapi::wide::getCurrentDirectory() + L"\\filename.txt";

  DWORD bufferLength = 32767;
  std::unique_ptr<wchar_t[]> buffer(new wchar_t[bufferLength]);
  LPWSTR filePart = nullptr;

  DWORD res = usvfs::hook_GetFullPathNameW(L"filename.txt", bufferLength, buffer.get(),
&filePart);

  ASSERT_NE(0UL, res);
  ASSERT_EQ(expected, std::wstring(buffer.get()));
}*/

// small wrapper to call usvfs::hook_NtOpenFile with a path
//
// at some point in time, changes were made to USVFS such that calling a hooked
// function from a handle obtained from a non-hooked function would not work anymore,
// meaning that function such as CreateFileW that have no hook equivalent cannot
// be used to test hook functions
//
// this function is useful to simulate a CreateFileW by internally using the hook
// version of NtOpenFile
//
HANDLE hooked_NtOpenFile(LPCWSTR path, ACCESS_MASK accessMask, ULONG shareAccess,
                         ULONG openOptions)
{
  constexpr size_t BUFFER_SIZE = 2048;
  IO_STATUS_BLOCK statusBlock;
  OBJECT_ATTRIBUTES attributes;
  attributes.SecurityDescriptor       = 0;
  attributes.SecurityQualityOfService = 0;
  attributes.RootDirectory            = 0;
  attributes.Attributes               = 0;
  attributes.Length                   = sizeof(OBJECT_ATTRIBUTES);

  WCHAR stringBuffer[BUFFER_SIZE];
  UNICODE_STRING string;
  string.Buffer = stringBuffer;
  lstrcpyW(stringBuffer, L"\\??\\");
  lstrcatW(stringBuffer, path);
  string.Length         = static_cast<USHORT>(lstrlenW(stringBuffer) * 2);
  string.MaximumLength  = BUFFER_SIZE;
  attributes.ObjectName = &string;

  HANDLE ret = INVALID_HANDLE_VALUE;
  if (usvfs::hook_NtOpenFile(&ret, accessMask, &attributes, &statusBlock, shareAccess,
                             openOptions) != STATUS_SUCCESS) {
    return INVALID_HANDLE_VALUE;
  }

  return ret;
}

TEST_F(USVFSTest, NtQueryDirectoryFileRegularFile)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));

  HANDLE hdl =
      hooked_NtOpenFile(L"C:\\", FILE_GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

  IO_STATUS_BLOCK status;
  char buffer[1024];

  usvfs::hook_NtQueryDirectoryFile(hdl, nullptr, nullptr, nullptr, &status, buffer,
                                   1024, FileDirectoryInformation, TRUE, nullptr, TRUE);

  ASSERT_EQ(STATUS_SUCCESS, status.Status);

  usvfs::hook_NtClose(hdl);
}

TEST_F(USVFSTest, NtQueryDirectoryFileFindsVirtualFile)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();

  tree.addFile(L"C:\\np.exe", usvfs::RedirectionDataLocal(REAL_FILEA));

  HANDLE hdl =
      hooked_NtOpenFile(L"C:\\", FILE_GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

  IO_STATUS_BLOCK status;
  char buffer[1024];

  usvfs::UnicodeString fileName(L"np.exe");

  usvfs::hook_NtQueryDirectoryFile(hdl, nullptr, nullptr, nullptr, &status, buffer,
                                   1024, FileDirectoryInformation, TRUE,
                                   static_cast<PUNICODE_STRING>(fileName), TRUE);

  FILE_DIRECTORY_INFORMATION* info =
      reinterpret_cast<FILE_DIRECTORY_INFORMATION*>(buffer);
  ASSERT_EQ(STATUS_SUCCESS, status.Status);
  // the name is not terminated: its length is given
  ASSERT_EQ(std::wstring(L"np.exe"),
            std::wstring(info->FileName, info->FileNameLength / sizeof(wchar_t)));

  usvfs::hook_NtClose(hdl);
}

TEST_F(USVFSTest, NtQueryDirectoryFileExVirtualFile)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();

  tree.addFile(L"C:\\0123456789.txt", usvfs::RedirectionDataLocal(REAL_FILEA));
  tree.addFile(L"C:\\123456", usvfs::RedirectionDataLocal(REAL_FILEA));
  tree.addFile(L"C:\\abcdef", usvfs::RedirectionDataLocal(REAL_FILEA));
  tree.addFile(L"C:\\abcdefghijklmnopqrstuvwxyz.txt",
               usvfs::RedirectionDataLocal(REAL_FILEA));

  HANDLE hdl =
      hooked_NtOpenFile(L"C:\\", FILE_GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

  IO_STATUS_BLOCK status;

  constexpr size_t BUFFER_SIZE = 2048;
  char buffer[BUFFER_SIZE];

  std::vector<std::wstring> foundFiles;
  while (usvfs::hook_NtQueryDirectoryFileEx(
             hdl, nullptr, nullptr, nullptr, &status, buffer, BUFFER_SIZE,
             FileFullDirectoryInformation, 0, nullptr) == STATUS_SUCCESS) {
    std::size_t offset = 0;
    while (offset < BUFFER_SIZE) {
      const auto* info = reinterpret_cast<FILE_FULL_DIR_INFORMATION*>(buffer + offset);
      foundFiles.emplace_back(info->FileName, info->FileNameLength / sizeof(wchar_t));

      if (info->NextEntryOffset == 0) {
        break;  // no more entries
      }

      offset += info->NextEntryOffset;
    }
  }

  ASSERT_THAT(foundFiles,
              ::testing::IsSupersetOf({L"0123456789.txt", L"123456", L"abcdef",
                                       L"abcdefghijklmnopqrstuvwxyz.txt"}));

  usvfs::hook_NtClose(hdl);
}

TEST_F(USVFSTest, NtQueryObjectVirtualFile)
{
  std::wstring c_drive_device;
  {
    // find the device path for C:
    HANDLE hdl = ::CreateFileW(
        L"C:\\", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

    char buffer[2048];
    ASSERT_EQ(STATUS_SUCCESS, ::NtQueryObject(hdl, ObjectNameInformation, buffer,
                                              sizeof(buffer), nullptr));

    OBJECT_NAME_INFORMATION* information =
        reinterpret_cast<OBJECT_NAME_INFORMATION*>(buffer);

    c_drive_device =
        std::wstring(information->Name.Buffer, information->Name.Length / 2);

    ::CloseHandle(hdl);
  }

  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();

  tree.addFile(L"C:\\np.exe", usvfs::RedirectionDataLocal(REAL_FILEA));

  HANDLE hdl = hooked_NtOpenFile(L"C:\\np.exe", FILE_GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 FILE_NON_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl) << "last error=" << ::GetLastError();

  {
    char buffer[1024];
    IO_STATUS_BLOCK status;
    const auto res = usvfs::hook_NtQueryInformationFile(
        hdl, &status, buffer, sizeof(buffer), FileNameInformation);
    ASSERT_EQ(STATUS_SUCCESS, res);
    ASSERT_EQ(STATUS_SUCCESS, status.Status);

    FILE_NAME_INFORMATION* fileNameInfo =
        reinterpret_cast<FILE_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(L"\\np.exe",
              std::wstring(fileNameInfo->FileName, fileNameInfo->FileNameLength / 2));
  }

  {
    char buffer[1024];
    IO_STATUS_BLOCK status;
    const auto res = usvfs::hook_NtQueryInformationFile(
        hdl, &status, buffer, sizeof(buffer), FileNormalizedNameInformation);
    ASSERT_EQ(STATUS_SUCCESS, res);
    ASSERT_EQ(STATUS_SUCCESS, status.Status);
    ASSERT_EQ(sizeof(ULONG) + 7 * 2, status.Information);

    FILE_NAME_INFORMATION* fileNameInfo =
        reinterpret_cast<FILE_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(L"\\np.exe",
              std::wstring(fileNameInfo->FileName, fileNameInfo->FileNameLength / 2));
  }

  // buffer of size should be too small for the original path (\Windows\notepad.exe)
  // but not for \np.exe
  {
    // the required size should be sizeof(ULONG) + 7 * 2 but apparently that is
    // not enough for the CI so using 16 * 2 which should be large enough for
    // the hooked version, but still too short for the non-hooked one
    char buffer[sizeof(ULONG) + 7 * 2];
    IO_STATUS_BLOCK status;
    NTSTATUS res;

    res = ::NtQueryInformationFile(hdl, &status, buffer, sizeof(buffer),
                                   FileNameInformation);
    ASSERT_EQ(STATUS_BUFFER_OVERFLOW, res);
    ASSERT_EQ(STATUS_BUFFER_OVERFLOW, status.Status);

    res = usvfs::hook_NtQueryInformationFile(hdl, &status, buffer, sizeof(buffer),
                                             FileNameInformation);
    ASSERT_EQ(STATUS_SUCCESS, res);
    ASSERT_EQ(STATUS_SUCCESS, status.Status);
    ASSERT_EQ(sizeof(ULONG) + 7 * 2, status.Information);

    FILE_NAME_INFORMATION* fileNameInfo =
        reinterpret_cast<FILE_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(L"\\np.exe",
              std::wstring(fileNameInfo->FileName, fileNameInfo->FileNameLength / 2));
  }

  {
    char buffer[2048];
    const auto res = usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer,
                                               sizeof(buffer), nullptr);
    ASSERT_EQ(STATUS_SUCCESS, res);

    OBJECT_NAME_INFORMATION* information =
        reinterpret_cast<OBJECT_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(c_drive_device + L"np.exe",
              std::wstring(information->Name.Buffer,
                           information->Name.Length / sizeof(wchar_t)));
  }

  {
    // expected length is sizeof struct + size of path (in bytes), including the
    // null-character
    const auto expectedLength =
        sizeof(OBJECT_NAME_INFORMATION) + c_drive_device.size() * 2 + 12 + 2;
    ULONG requiredLength;
    NTSTATUS res;
    char buffer[2048];

    res =
        usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer,
                                  sizeof(OBJECT_NAME_INFORMATION) - 1, &requiredLength);
    ASSERT_EQ(STATUS_INFO_LENGTH_MISMATCH, res);
    ASSERT_EQ(expectedLength, requiredLength);

    res = usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer,
                                    sizeof(OBJECT_NAME_INFORMATION), &requiredLength);
    ASSERT_EQ(STATUS_BUFFER_OVERFLOW, res);
    ASSERT_EQ(expectedLength, requiredLength);
  }

  usvfs::hook_NtClose(hdl);
}

// the list of the files opened through the VFS: a rerouted file opened to read is noted
// once, an open that only reads attributes is not
TEST_F(USVFSTest, TraceNotesReroutedReads)
{
  auto params = defaultUsvfsParams("usvfs_trace_test");
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();
  tree.addFile(L"C:\\tracetest_read.exe", usvfs::RedirectionDataLocal(REAL_FILEA));
  tree.addFile(L"C:\\tracetest_attributes.exe", usvfs::RedirectionDataLocal(REAL_FILEA));

  ASSERT_TRUE(usvfs::trace::start("usvfs_trace_test"));

  for (int i = 0; i < 2; ++i) {
    HANDLE hdl = hooked_NtOpenFile(L"C:\\tracetest_read.exe", FILE_GENERIC_READ,
                                   FILE_SHARE_READ,
                                   FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_NE(INVALID_HANDLE_VALUE, hdl);
    usvfs::hook_NtClose(hdl);
  }
  HANDLE hdl = hooked_NtOpenFile(L"C:\\tracetest_attributes.exe",
                                 FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ,
                                 FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl);
  usvfs::hook_NtClose(hdl);

  wchar_t temp[MAX_PATH] = {};
  ASSERT_NE(0u, GetTempPathW(MAX_PATH, temp));
  const std::wstring file = std::wstring(temp) + L"usvfs_trace_test.txt";
  ASSERT_EQ(1u, usvfs::trace::save(file.c_str()));

  std::ifstream in(file, std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  in.close();
  DeleteFileW(file.c_str());
  std::replace(text.begin(), text.end(), '/', '\\');
  std::transform(text.begin(), text.end(), text.begin(), [](char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  });
  ASSERT_EQ(std::string("c:\\windows\\notepad.exe\n"), text);

  // a new list starts empty
  ASSERT_TRUE(usvfs::trace::start("usvfs_trace_test"));
  ASSERT_EQ(0u, usvfs::trace::save(file.c_str()));
}

// FILE_OVERWRITE_IF of winternl.h
constexpr ULONG kOverwriteIf = 0x00000005;

// NtCreateFile through its hook, with a full path (root == nullptr) or a name relative
// to the handle root
static NTSTATUS hooked_NtCreateFile(HANDLE root, const std::wstring& name,
                                    ACCESS_MASK access, ULONG disposition, HANDLE* out)
{
  std::wstring full = root == nullptr ? L"\\??\\" + name : name;
  UNICODE_STRING string;
  string.Buffer        = full.data();
  string.Length        = static_cast<USHORT>(full.size() * sizeof(WCHAR));
  string.MaximumLength = string.Length;
  OBJECT_ATTRIBUTES attributes;
  attributes.Length                   = sizeof(OBJECT_ATTRIBUTES);
  attributes.RootDirectory            = root;
  attributes.ObjectName               = &string;
  attributes.Attributes               = 0x40;  // OBJ_CASE_INSENSITIVE
  attributes.SecurityDescriptor       = nullptr;
  attributes.SecurityQualityOfService = nullptr;
  IO_STATUS_BLOCK statusBlock;
  *out = INVALID_HANDLE_VALUE;
  return usvfs::hook_NtCreateFile(out, access | SYNCHRONIZE, &attributes, &statusBlock,
                                  nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                  disposition,
                                  FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                                  nullptr, 0);
}

// CopyFile creates the streams of the copy (Zone.Identifier of a downloaded file)
// relative to the handle of the new file. A copy outside the VFS is a handle the hooks
// keep no path for: the stream name alone was taken relative to the current directory,
// and below a create target it went to the overwrite folder as "overwrite\:stream", an
// invalid name (ERROR_INVALID_NAME from CopyFile, for programs MO2 starts in Data).
TEST_F(USVFSTest, StreamOfUntrackedHandleIsNotRerouted)
{
  auto params = defaultUsvfsParams("usvfs_stream_test");
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));

  wchar_t temp[MAX_PATH] = {};
  ASSERT_NE(0u, GetTempPathW(MAX_PATH, temp));
  const std::wstring base      = std::wstring(temp) + L"usvfs_stream_test";
  const std::wstring data      = base + L"\\data";
  const std::wstring overwrite = base + L"\\overwrite";
  const std::wstring out       = base + L"\\out";
  for (const auto& dir : {base, data, overwrite, out}) {
    CreateDirectoryW(dir.c_str(), nullptr);
  }
  // the data folder, created into overwrite, as MO2 links its overwrite folder: the
  // folders above it first, as usvfsVirtualLinkDirectoryStatic adds them
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();
  for (size_t sep = data.find(L'\\'); sep != std::wstring::npos;
       sep           = data.find(L'\\', sep + 1)) {
    const std::wstring folder = data.substr(0, sep);
    tree.addDirectory(folder.c_str(),
                      usvfs::RedirectionDataLocal(
                          ush::string_cast<std::string>(folder, ush::CodePage::UTF8) +
                          "\\"),
                      usvfs::shared::FLAG_DUMMY, false);
  }
  tree.addDirectory(data.c_str(),
                    usvfs::RedirectionDataLocal(
                        ush::string_cast<std::string>(overwrite, ush::CodePage::UTF8) +
                        "\\"),
                    usvfs::shared::FLAG_DIRECTORY | usvfs::shared::FLAG_CREATETARGET,
                    true);

  // the copy is created before the current directory changes: the hooks are not
  // installed here, so SetCurrentDirectoryW closes the handle of the first current
  // directory without the hooked NtClose, and the tracker keeps its path, which a new
  // handle with the same value would then be given
  const std::wstring copy = out + L"\\copy.esp";
  HANDLE file             = INVALID_HANDLE_VALUE;
  HANDLE stream           = INVALID_HANDLE_VALUE;
  const NTSTATUS fileRes =
      hooked_NtCreateFile(nullptr, copy, FILE_GENERIC_WRITE, kOverwriteIf, &file);

  wchar_t previous[MAX_PATH] = {};
  GetCurrentDirectoryW(MAX_PATH, previous);
  const bool inData = SetCurrentDirectoryW(data.c_str()) != FALSE;
  const NTSTATUS streamRes =
      fileRes == STATUS_SUCCESS
          ? hooked_NtCreateFile(file, L":Zone.Identifier:$DATA", FILE_GENERIC_WRITE,
                                kOverwriteIf, &stream)
          : fileRes;
  SetCurrentDirectoryW(previous);
  if (stream != INVALID_HANDLE_VALUE) {
    usvfs::hook_NtClose(stream);
  }
  if (file != INVALID_HANDLE_VALUE) {
    usvfs::hook_NtClose(file);
  }

  const bool streamOnCopy =
      GetFileAttributesW((copy + L":Zone.Identifier").c_str()) != INVALID_FILE_ATTRIBUTES;
  bool overwriteEmpty = true;
  WIN32_FIND_DATAW fd;
  HANDLE find = FindFirstFileW((overwrite + L"\\*").c_str(), &fd);
  if (find != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
        overwriteEmpty = false;
      }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
  }

  DeleteFileW(copy.c_str());
  for (const auto& dir : {out, overwrite, data, base}) {
    RemoveDirectoryW(dir.c_str());
  }

  ASSERT_TRUE(inData);
  ASSERT_EQ(STATUS_SUCCESS, fileRes);
  ASSERT_EQ(STATUS_SUCCESS, streamRes);
  ASSERT_TRUE(streamOnCopy);
  ASSERT_TRUE(overwriteEmpty);
}

// what the processes found missing on the disk stays known while files are only written:
// creating a file, or closing a handle that can rename or delete one, ends it
TEST_F(USVFSTest, DiskChangesAreCreationsRenamesAndDeletions)
{
  // the instance of the other tests: a process keeps the counters of its first one
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::shared::attachTreeGeneration("usvfs_test");

  wchar_t temp[MAX_PATH] = {};
  ASSERT_NE(0u, GetTempPathW(MAX_PATH, temp));
  const std::wstring path = std::wstring(temp) + L"usvfs_disk_changes_test.txt";
  DeleteFileW(path.c_str());

  const auto openAndClose = [&](ACCESS_MASK access, LONG64& opened, LONG64& closed) {
    const LONG64 before = usvfs::shared::diskChanges();
    HANDLE file         = INVALID_HANDLE_VALUE;
    const NTSTATUS res  = hooked_NtCreateFile(nullptr, path, access, kOverwriteIf, &file);
    opened              = usvfs::shared::diskChanges() - before;
    if (file != INVALID_HANDLE_VALUE) {
      usvfs::hook_NtClose(file);
    }
    closed = usvfs::shared::diskChanges() - before - opened;
    return res;
  };

  LONG64 opened = 0, closed = 0;
  const NTSTATUS created = openAndClose(FILE_GENERIC_WRITE, opened, closed);
  EXPECT_GT(opened, 0);
  EXPECT_EQ(0, closed);

  const NTSTATUS written = openAndClose(FILE_GENERIC_WRITE, opened, closed);
  EXPECT_EQ(0, opened);
  EXPECT_EQ(0, closed);

  const NTSTATUS movable = openAndClose(FILE_GENERIC_WRITE | DELETE, opened, closed);
  EXPECT_EQ(0, opened);
  EXPECT_GT(closed, 0);

  DeleteFileW(path.c_str());
  EXPECT_EQ(STATUS_SUCCESS, created);
  EXPECT_EQ(STATUS_SUCCESS, written);
  EXPECT_EQ(STATUS_SUCCESS, movable);
}

TEST_F(USVFSTestAuto, CannotCreateLinkToFileInNonexistantDirectory)
{
  ASSERT_EQ(FALSE, usvfsVirtualLinkFile(
                       REAL_FILEW, L"c:/this_directory_shouldnt_exist/np.exe", FALSE));
}

TEST_F(USVFSTestAuto, CanCreateMultipleLinks)
{
  static LPCWSTR outFile            = LR"(C:\np.exe)";
  static LPCWSTR outDir             = LR"(C:\logs)";
  static LPCWSTR outDirCanonizeTest = LR"(C:\.\not/../logs\.\a\.\b\.\c\..\.\..\.\..\)";
  ASSERT_EQ(TRUE, usvfsVirtualLinkFile(REAL_FILEW, outFile, 0));
  ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryStatic(REAL_DIRW, outDir, 0));

  // both file and dir exist and have the correct type
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(outFile));
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(outDir));
  ASSERT_EQ(0UL, usvfs::hook_GetFileAttributesW(outFile) & FILE_ATTRIBUTE_DIRECTORY);
  ASSERT_NE(0UL, usvfs::hook_GetFileAttributesW(outDir) & FILE_ATTRIBUTE_DIRECTORY);
  ASSERT_NE(0UL, usvfs::hook_GetFileAttributesW(outDirCanonizeTest) &
                     FILE_ATTRIBUTE_DIRECTORY);
}

namespace
{
std::string dumpOfTree()
{
  size_t size = 0;
  usvfsCreateVFSDump(nullptr, &size);
  std::string dump(size + 1, '\0');
  size = dump.size();
  usvfsCreateVFSDump(dump.data(), &size);
  dump.resize(strnlen(dump.data(), dump.size()));
  return dump;
}
}  // namespace

TEST_F(USVFSTestAuto, SavedMappingsLoadAsTheyWere)
{
  wchar_t temp[MAX_PATH];
  ASSERT_NE(0u, GetTempPathW(MAX_PATH, temp));
  const std::wstring file =
      std::wstring(temp) + L"usvfs_tree_" + std::to_wstring(GetCurrentProcessId());
  const BYTE id[16]    = {1, 2, 3};
  const BYTE other[16] = {1, 2, 4};

  usvfsClearVirtualMappings();
  // enough to fill several blocks: the tree starts at 4 MiB
  std::wstring listing;
  for (int d = 0; d < 40; ++d) {
    const std::wstring dir = L"folder" + std::to_wstring(d) + L"\\";
    listing += dir + L'\0';
    for (int f = 0; f < 500; ++f) {
      listing += dir + L"file" + std::to_wstring(f) + (f % 50 ? L".txt" : L".dll") +
                 L'\0';
    }
  }
  listing += L'\0';
  ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryListing(
                      REAL_DIRW, LR"(C:\logs)", LINKFLAG_RECURSIVE, listing.c_str()));
  ASSERT_EQ(TRUE, usvfsVirtualLinkFile(REAL_FILEW, LR"(C:\np.exe)", 0));
  const std::string before = dumpOfTree();
  ASSERT_GT(before.size(), 500000u);

  // a cancelled save leaves nothing
  const volatile LONG cancel = 1;
  EXPECT_EQ(FALSE, usvfsSaveMappings(file.c_str(), id, &cancel));
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, GetFileAttributesW(file.c_str()));

  ASSERT_EQ(TRUE, usvfsSaveMappings(file.c_str(), id, nullptr));

  // published links, then others, are both replaced
  usvfsPublishMappings();
  usvfsClearVirtualMappings();
  ASSERT_NE(before, dumpOfTree());
  EXPECT_EQ(FALSE, usvfsLoadMappings(file.c_str(), other));
  ASSERT_EQ(TRUE, usvfsLoadMappings(file.c_str(), id));
  EXPECT_EQ(before, dumpOfTree());
  EXPECT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(LR"(C:\np.exe)"));

  // the loaded tree takes links, grows, and is published like another
  usvfsPublishMappings();
  EXPECT_EQ(before, dumpOfTree());
  ASSERT_EQ(TRUE, usvfsVirtualLinkFile(REAL_FILEW, LR"(C:\np2.exe)", 0));
  ASSERT_EQ(TRUE, usvfsVirtualLinkReserve(200000, 10000000));
  EXPECT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(LR"(C:\np2.exe)"));

  // a damaged file is refused, and the links can be made again
  {
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(INVALID_HANDLE_VALUE, h);
    SetFilePointer(h, 20000, nullptr, FILE_BEGIN);
    const char junk[64] = "junk";
    DWORD n             = 0;
    WriteFile(h, junk, sizeof(junk), &n, nullptr);
    CloseHandle(h);
  }
  EXPECT_EQ(FALSE, usvfsLoadMappings(file.c_str(), id));
  usvfsClearVirtualMappings();
  EXPECT_EQ(TRUE, usvfsVirtualLinkFile(REAL_FILEW, LR"(C:\np3.exe)", 0));
  EXPECT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(LR"(C:\np3.exe)"));

  DeleteFileW(file.c_str());
}

namespace
{
// a made-up source: the names of its files and folders, relative, parents first
using FakeSource = std::set<std::wstring>;

std::wstring listingOf(const FakeSource& source)
{
  std::wstring listing;
  for (const std::wstring& entry : source) {
    listing += entry + L'\0';
  }
  return listing + L'\0';
}

// what a source holds directly in a folder ("" or "a\\b\\"), or nothing when it does not
// have the folder
std::optional<std::wstring> levelOf(const FakeSource& source, const std::wstring& folder)
{
  if (!folder.empty() && !source.contains(folder)) {
    return {};
  }
  std::wstring listing;
  for (const std::wstring& entry : source) {
    if (entry.size() > folder.size() && entry.starts_with(folder)) {
      const size_t slash = entry.find(L'\\', folder.size());
      if (slash == std::wstring::npos || slash + 1 == entry.size()) {
        listing += entry.substr(folder.size()) + L'\0';
      }
    }
  }
  return listing + L'\0';
}

FakeSource randomSource(std::mt19937& random)
{
  const auto pick = [&](int n) {
    return static_cast<int>(random() % n);
  };
  FakeSource source;
  for (int i = pick(12); i > 0; --i) {
    std::wstring path;
    for (int depth = pick(4); depth > 0; --depth) {
      path += L"dir" + std::to_wstring(pick(3)) + L"\\";
      source.insert(path);
    }
    static const wchar_t* const suffixes[] = {L".txt", L".dll", L".exe", L".skipped"};
    source.insert(path + L"file" + std::to_wstring(pick(5)) + suffixes[pick(4)]);
  }
  return source;
}
}  // namespace

TEST_F(USVFSTestAuto, RelinkedDirectoriesAreAsLinkedAgain)
{
  usvfsClearSkipFileSuffixes();
  usvfsAddSkipFileSuffix(L".skipped");
  usvfsClearSkipDirectories();

  const std::wstring destination = LR"(C:\logs)";
  const auto flagsOf             = [](size_t index) -> unsigned int {
    // one source in the middle and the last one take the new files
    return LINKFLAG_RECURSIVE |
           (index == 9 || index == 4 ? LINKFLAG_CREATETARGET : 0);
  };
  const auto nameOf = [](size_t id) {
    return LR"(C:\made up/mod)" + std::to_wstring(id);
  };

  std::mt19937 random(20261229);
  std::vector<std::pair<size_t, FakeSource>> sources;
  size_t nextId = 0;
  for (int i = 0; i < 10; ++i) {
    sources.emplace_back(nextId++, randomSource(random));
  }

  const auto linkAll = [&] {
    usvfsClearVirtualMappings();
    for (size_t i = 0; i < sources.size(); ++i) {
      ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryListing(
                          nameOf(sources[i].first).c_str(), destination.c_str(),
                          flagsOf(i), listingOf(sources[i].second).c_str()));
    }
  };

  linkAll();
  EXPECT_EQ(TRUE, usvfsMappingsUnpublished());
  usvfsPublishMappings();
  EXPECT_EQ(FALSE, usvfsMappingsUnpublished());

  for (int round = 0; round < 200; ++round) {
    // a source is changed, replaced by another, or moved
    const size_t at = random() % sources.size();
    switch (random() % 3) {
    case 0:
      sources[at].second = randomSource(random);
      break;
    case 1:
      usvfsVirtualForgetSource(nameOf(sources[at].first).c_str());
      sources[at] = {nextId++, randomSource(random)};
      break;
    default:
      std::swap(sources[at], sources[random() % sources.size()]);
      break;
    }

    std::set<std::wstring> folders{L""};
    for (const auto& [id, source] : sources) {
      for (const std::wstring& entry : source) {
        if (entry.ends_with(L'\\')) {
          folders.insert(entry);
        }
      }
    }
    // the order of the names has the parents first
    for (const std::wstring& folder : folders) {
      std::vector<std::wstring> paths, listings;
      std::vector<unsigned int> flags;
      for (size_t i = 0; i < sources.size(); ++i) {
        if (const auto level = levelOf(sources[i].second, folder)) {
          std::wstring path = nameOf(sources[i].first) + L"\\" + folder;
          path.pop_back();
          paths.push_back(path);
          listings.push_back(*level);
          flags.push_back(flagsOf(i));
        }
      }
      std::vector<usvfsDirectorySource> given;
      for (size_t i = 0; i < paths.size(); ++i) {
        given.push_back({paths[i].c_str(), flags[i], listings[i].c_str()});
      }
      std::wstring path = destination + L"\\" + folder;
      path.pop_back();
      ASSERT_EQ(TRUE,
                usvfsVirtualRelinkDirectory(path.c_str(), given.data(), given.size()));
    }

    const std::string relinked = dumpOfTree();
    linkAll();
    ASSERT_EQ(dumpOfTree(), relinked) << "round " << round;
  }

  // a name that is a file here and a directory there is refused, as is a directory that
  // is not in the VFS
  const usvfsDirectorySource mixed[] = {{L"C:\\made up\\a", 0, L"name\\\0"},
                                        {L"C:\\made up\\b", 0, L"name\0"}};
  EXPECT_EQ(FALSE, usvfsVirtualRelinkDirectory(destination.c_str(), mixed, 2));
  EXPECT_EQ(FALSE, usvfsVirtualRelinkDirectory(LR"(C:\not linked)", mixed, 1));

  // the case of a name is the one of the first source that has it
  usvfsClearVirtualMappings();
  ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryListing(L"C:\\made up\\b",
                                                   destination.c_str(),
                                                   LINKFLAG_RECURSIVE, L"NAME\0"));
  const usvfsDirectorySource cases[] = {{L"C:\\made up\\a", 0, L"name\0"},
                                        {L"C:\\made up\\b", 0, L"NAME\0"}};
  ASSERT_EQ(TRUE, usvfsVirtualRelinkDirectory(destination.c_str(), cases, 2));
  EXPECT_NE(std::string::npos, dumpOfTree().find("name -> "));

  usvfsClearSkipFileSuffixes();
}

int main(int argc, char** argv)
{
  using namespace test;

  auto dllPath = path_of_usvfs_lib(platform_dependant_executable("usvfs", "dll"));
  ScopedLoadLibrary loadDll(dllPath.c_str());
  if (!loadDll) {
    std::wcerr << L"failed to load usvfs dll: " << dllPath.c_str() << L", "
               << GetLastError() << std::endl;
    return 1;
  }

  // note: this makes the logger available only to functions statically linked to the
  // test binary, not those called in the dll
  auto logger = spdlog::stdout_logger_mt("usvfs");
  logger->set_level(spdlog::level::warn);
  testing::InitGoogleTest(&argc, argv);
  int res = RUN_ALL_TESTS();

  return res;
}
