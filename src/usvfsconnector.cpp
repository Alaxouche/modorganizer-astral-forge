/*
Copyright (C) 2015 Sebastian Herbord. All rights reserved.

This file is part of Mod Organizer.

Mod Organizer is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Mod Organizer is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Mod Organizer.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "usvfsconnector.h"
#include "envmodule.h"
#include "multiprocess.h"
#include "organizercore.h"
#include "settings.h"
#include "shared/util.h"
#include "thread_utils.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QProgressDialog>
#include <QSaveFile>
#include <QStorageInfo>
#include <QTemporaryFile>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <format>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <qstandardpaths.h>
#include <scopeguard.h>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <usvfs.h>

#include <tlhelp32.h>

static const char SHMID[] = "mod_organizer_instance";
using namespace MOBase;

namespace
{
bool otherInstanceRunning();
}

std::string to_hex(void* bufferIn, size_t bufferSize)
{
  unsigned char* buffer = static_cast<unsigned char*>(bufferIn);
  std::ostringstream temp;
  temp << std::hex;
  for (size_t i = 0; i < bufferSize; ++i) {
    temp << std::setfill('0') << std::setw(2) << (unsigned int)buffer[i];
    if ((i % 16) == 15) {
      temp << "\n";
    } else {
      temp << " ";
    }
  }
  return temp.str();
}

LogWorker::LogWorker()
    : m_Buffer(1024, '\0'), m_QuitRequested(false),
      m_LogFile(
          qApp->property("dataPath").toString() +
          QString("/logs/usvfs-%1.log")
              .arg(QDateTime::currentDateTimeUtc().toString("yyyy-MM-dd_hh-mm-ss")))
{
  m_LogFile.open(QIODevice::WriteOnly);
  log::debug("usvfs log messages are written to {}", m_LogFile.fileName());
}

LogWorker::~LogWorker() {}

void LogWorker::process()
{
  MOShared::SetThisThreadName("LogWorker");

  int noLogCycles = 0;
  while (!m_QuitRequested) {
    if (usvfsGetLogMessages(&m_Buffer[0], m_Buffer.size(), false)) {
      m_LogFile.write(m_Buffer.c_str());
      m_LogFile.write("\n");
      m_LogFile.flush();
      noLogCycles = 0;
    } else {
      QThread::msleep(std::min(40, noLogCycles) * 5);
      ++noLogCycles;
    }
  }
  emit finished();
}

void LogWorker::exit()
{
  m_QuitRequested = true;
}

LogLevel toUsvfsLogLevel(log::Levels level)
{
  switch (level) {
  case log::Info:
    return LogLevel::Info;
  case log::Warning:
    return LogLevel::Warning;
  case log::Error:
    return LogLevel::Error;
  case log::Debug:  // fall-through
  default:
    return LogLevel::Debug;
  }
}

CrashDumpsType toUsvfsCrashDumpsType(env::CoreDumpTypes type)
{
  switch (type) {
  case env::CoreDumpTypes::None:
    return CrashDumpsType::None;

  case env::CoreDumpTypes::Data:
    return CrashDumpsType::Data;

  case env::CoreDumpTypes::Full:
    return CrashDumpsType::Full;

  case env::CoreDumpTypes::Mini:
  default:
    return CrashDumpsType::Mini;
  }
}

UsvfsConnector::UsvfsConnector()
{
  using namespace std::chrono;

  const auto& s = Settings::instance();

  const LogLevel logLevel = toUsvfsLogLevel(s.diagnostics().logLevel());
  const auto dumpType     = toUsvfsCrashDumpsType(s.diagnostics().coreDumpType());
  const auto delay        = duration_cast<milliseconds>(s.diagnostics().spawnDelay());
  std::string dumpPath =
      MOShared::ToString(OrganizerCore::getGlobalCoreDumpPath(), true);

  usvfsParameters* params = usvfsCreateParameters();

  // one VFS per installation: a Mod Organizer of another folder (another game)
  // running a program at the same time must not share or replace this one
  const std::string instanceName =
      std::string(SHMID) + "_" + MOMultiProcess::installationId().toStdString();
  usvfsSetInstanceName(params, instanceName.c_str());
  usvfsSetDebugMode(params, false);
  usvfsSetLogLevel(params, logLevel);
  usvfsSetCrashDumpType(params, dumpType);
  usvfsSetCrashDumpPath(params, dumpPath.c_str());
  usvfsSetProcessDelay(params, delay.count());

  usvfsInitLogging(false);

  log::debug("initializing usvfs:\n"
             " . instance: {}\n"
             " . log: {}\n"
             " . dump: {} ({})",
             instanceName, usvfsLogLevelToString(logLevel), dumpPath.c_str(),
             usvfsCrashDumpTypeToString(dumpType));

  usvfsCreateVFS(params);
  usvfsFreeParameters(params);

  usvfsClearExecutableBlacklist();
  for (auto exec : s.executablesBlacklist().split(";")) {
    std::wstring buf = exec.toStdWString();
    usvfsBlacklistExecutable(buf.data());
  }

  usvfsClearSkipFileSuffixes();
  for (auto& suffix : s.skipFileSuffixes()) {
    if (suffix.isEmpty()) {
      continue;
    }
    std::wstring buf = suffix.toStdWString();
    usvfsAddSkipFileSuffix(buf.data());
  }

  usvfsClearSkipDirectories();
  for (auto& dir : s.skipDirectories()) {
    std::wstring buf = dir.toStdWString();
    usvfsAddSkipDirectory(buf.data());
  }

  setSkipSettings(s.skipFileSuffixes(), s.skipDirectories());

  usvfsClearLibraryForceLoads();

  m_OtherInstanceCheck.setInterval(2000);
  connect(&m_OtherInstanceCheck, &QTimer::timeout, this, [this] {
    if (m_HasLastMapping && !m_OtherInstanceResult.isRunning()) {
      m_OtherInstanceResult.setFuture(QtConcurrent::run(&otherInstanceRunning));
    }
  });
  connect(&m_OtherInstanceResult, &QFutureWatcher<bool>::finished, this, [this] {
    // a build that runs decides for itself
    std::unique_lock lock(m_BuildMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
      return;
    }
    // said once, when it makes the next launch rebuild
    if (m_HasLastMapping && m_OtherInstanceResult.result()) {
      log::info("another Mod Organizer is running: the next launch rebuilds the VFS");
      forgetLastMapping();
    }
  });

  m_LogWorker.moveToThread(&m_WorkerThread);

  connect(&m_WorkerThread, SIGNAL(started()), &m_LogWorker, SLOT(process()));
  connect(&m_LogWorker, SIGNAL(finished()), &m_WorkerThread, SLOT(quit()));

  m_WorkerThread.start(QThread::LowestPriority);
}

UsvfsConnector::~UsvfsConnector()
{
  usvfsDisconnectVFS();
  m_LogWorker.exit();
  m_WorkerThread.quit();
  m_WorkerThread.wait();
}

namespace
{

bool sameMapping(const MappingType& a, const MappingType& b)
{
  return std::equal(
      a.begin(), a.end(), b.begin(), b.end(), [](const Mapping& x, const Mapping& y) {
        return x.isDirectory == y.isDirectory && x.createTarget == y.createTarget &&
               x.source.compare(y.source, Qt::CaseInsensitive) == 0 &&
               x.destination.compare(y.destination, Qt::CaseInsensitive) == 0;
      });
}

// what differs between two mappings, for the log: their sizes and the first entry that
// is not the same
QString mappingChange(const MappingType& now, const MappingType& last)
{
  QString text = QString("%1 mappings, %2 before").arg(now.size()).arg(last.size());
  const size_t common = std::min(now.size(), last.size());
  for (size_t i = 0; i < common; ++i) {
    const Mapping& a = now[i];
    const Mapping& b = last[i];
    if (a.isDirectory != b.isDirectory || a.createTarget != b.createTarget ||
        a.source.compare(b.source, Qt::CaseInsensitive) != 0 ||
        a.destination.compare(b.destination, Qt::CaseInsensitive) != 0) {
      return text +
             QString("; the first to differ is #%1, %2 -> %3, which was %4 -> %5")
                 .arg(i)
                 .arg(a.source, a.destination, b.source, b.destination);
    }
  }
  return text;
}

bool sameTime(const FILETIME& a, const FILETIME& b)
{
  return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
}

std::wstring lowerCase(const wchar_t* s)
{
  std::wstring r(s);
  CharLowerBuffW(r.data(), static_cast<DWORD>(r.size()));
  return r;
}

// the entries of a folder, without . and ..; calls f(name, data) for each
template <class F>
bool forEachEntry(const std::wstring& folder, F&& f)
{
  WIN32_FIND_DATAW data;
  HANDLE h =
      FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &data,
                       FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) {
    return GetLastError() == ERROR_FILE_NOT_FOUND;
  }

  do {
    if (wcscmp(data.cFileName, L".") != 0 && wcscmp(data.cFileName, L"..") != 0) {
      f(data);
    }
  } while (FindNextFileW(h, &data));

  FindClose(h);
  return true;
}

std::vector<std::wstring> sortedNames(const std::wstring& folder)
{
  std::vector<std::wstring> names;
  forEachEntry(folder, [&](const WIN32_FIND_DATAW& data) {
    names.push_back(lowerCase(data.cFileName));
  });
  std::sort(names.begin(), names.end());
  return names;
}

// usvfsVirtualLinkDirectoryListing, which only the usvfs builds that link a directory
// from a listing have; MO2_VFS_NO_LISTING links everything from the disk, as before
using LinkDirectoryListing = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, unsigned int, LPCWSTR);

LinkDirectoryListing linkDirectoryListing()
{
  static const LinkDirectoryListing f = [] {
    if (qEnvironmentVariableIsSet("MO2_VFS_NO_LISTING")) {
      return LinkDirectoryListing(nullptr);
    }
    return reinterpret_cast<LinkDirectoryListing>(GetProcAddress(
        GetModuleHandleW(L"usvfs_x64.dll"), "usvfsVirtualLinkDirectoryListing"));
  }();
  return f;
}

// usvfsVirtualLinkReserve, which only the usvfs builds that can size the tree up front
// have; MO2_VFS_NO_RESERVE leaves the tree to grow by doubling, as before
using LinkReserve = BOOL(WINAPI*)(size_t, size_t);

LinkReserve linkReserve()
{
  static const LinkReserve f = [] {
    if (qEnvironmentVariableIsSet("MO2_VFS_NO_RESERVE")) {
      return LinkReserve(nullptr);
    }
    return reinterpret_cast<LinkReserve>(
        GetProcAddress(GetModuleHandleW(L"usvfs_x64.dll"), "usvfsVirtualLinkReserve"));
  }();
  return f;
}

// usvfsSaveMappings and usvfsLoadMappings, which only the usvfs builds that keep the
// tree on the disk have; MO2_NO_VFS_CACHE builds it in each session, as before
using SaveMappings = BOOL(WINAPI*)(LPCWSTR, const BYTE*, const volatile LONG*);
using LoadMappings = BOOL(WINAPI*)(LPCWSTR, const BYTE*);

struct TreeFile
{
  SaveMappings save = nullptr;
  LoadMappings load = nullptr;
};

const TreeFile& treeFile()
{
  static const TreeFile f = [] {
    TreeFile t;
    if (!qEnvironmentVariableIsSet("MO2_NO_VFS_CACHE")) {
      HMODULE dll = GetModuleHandleW(L"usvfs_x64.dll");
      t.save = reinterpret_cast<SaveMappings>(GetProcAddress(dll, "usvfsSaveMappings"));
      t.load = reinterpret_cast<LoadMappings>(GetProcAddress(dll, "usvfsLoadMappings"));
      if (t.save == nullptr || t.load == nullptr) {
        t = {};
      }
    }
    return t;
  }();
  return f;
}

// usvfsVirtualRelinkDirectory and its two companions, which only the usvfs builds that
// can change a part of the tree have; MO2_VFS_NO_RELINK builds all of it for any
// change, as before
struct DirectorySource
{
  LPCWSTR path;
  unsigned int flags;
  LPCWSTR listing;
};
using RelinkDirectory     = BOOL(WINAPI*)(LPCWSTR, const DirectorySource*, size_t);
using ForgetSource        = BOOL(WINAPI*)(LPCWSTR);
using MappingsUnpublished = BOOL(WINAPI*)();

struct Relink
{
  RelinkDirectory directory       = nullptr;
  ForgetSource forget             = nullptr;
  MappingsUnpublished unpublished = nullptr;

  explicit operator bool() const { return directory != nullptr; }
};

const Relink& relink()
{
  static const Relink f = [] {
    Relink r;
    if (!qEnvironmentVariableIsSet("MO2_VFS_NO_RELINK")) {
      HMODULE dll = GetModuleHandleW(L"usvfs_x64.dll");
      r.directory = reinterpret_cast<RelinkDirectory>(
          GetProcAddress(dll, "usvfsVirtualRelinkDirectory"));
      r.forget = reinterpret_cast<ForgetSource>(
          GetProcAddress(dll, "usvfsVirtualForgetSource"));
      r.unpublished = reinterpret_cast<MappingsUnpublished>(
          GetProcAddress(dll, "usvfsMappingsUnpublished"));
      if (r.directory == nullptr || r.forget == nullptr || r.unpublished == nullptr) {
        r = {};
      }
    }
    return r;
  }();
  return f;
}

// A path as the tree compares it: only the case of ASCII letters is ignored
std::wstring treeKey(std::wstring_view path)
{
  std::wstring key(path);
  for (wchar_t& c : key) {
    if (c >= L'A' && c <= L'Z') {
      c += L'a' - L'A';
    } else if (c == L'/') {
      c = L'\\';
    }
  }
  while (!key.empty() && key.back() == L'\\') {
    key.pop_back();
  }
  return key;
}

// which of these places, NoPlace left out, are not in the longest part that is still in
// order: what has to move to get from one order to the other
constexpr size_t NoPlace = static_cast<size_t>(-1);

std::vector<char> movedPlaces(const std::vector<size_t>& places)
{
  std::vector<char> moved(places.size(), 0);
  // the index in places of the last element of the best sequence of each length
  std::vector<size_t> ends;
  std::vector<size_t> previous(places.size(), NoPlace);
  for (size_t i = 0; i < places.size(); ++i) {
    if (places[i] == NoPlace) {
      continue;
    }
    moved[i]      = 1;
    const auto at = std::lower_bound(ends.begin(), ends.end(), places[i],
                                     [&](size_t index, size_t place) {
                                       return places[index] < place;
                                     });
    if (at != ends.begin()) {
      previous[i] = *std::prev(at);
    }
    if (at == ends.end()) {
      ends.push_back(i);
    } else {
      *at = i;
    }
  }
  for (size_t i = ends.empty() ? NoPlace : ends.back(); i != NoPlace; i = previous[i]) {
    moved[i] = 0;
  }
  return moved;
}

constexpr quint32 TreeInfoVersion = 1;

QString treePath(const QString& folder)
{
  return folder + "/vfs-tree.bin";
}

QString treeInfoPath(const QString& folder)
{
  return folder + "/vfs-tree.info";
}

void writeText(QDataStream& out, const std::wstring& s)
{
  out << QByteArray::fromRawData(reinterpret_cast<const char*>(s.data()),
                                 static_cast<qsizetype>(s.size() * sizeof(wchar_t)));
}

std::wstring readText(QDataStream& in)
{
  QByteArray bytes;
  in >> bytes;
  std::wstring s(static_cast<size_t>(bytes.size()) / sizeof(wchar_t), L'\0');
  std::memcpy(s.data(), bytes.constData(), s.size() * sizeof(wchar_t));
  return s;
}

// a hash of a mapping and the settings a build of it uses
QByteArray mappingHash(const MappingType& mapping, const QStringList& settings)
{
  QByteArray bytes;
  QDataStream out(&bytes, QIODevice::WriteOnly);
  out << settings;
  for (const Mapping& m : mapping) {
    out << m.source.toLower() << m.destination.toLower() << m.isDirectory
        << m.createTarget;
  }
  return QCryptographicHash::hash(bytes, QCryptographicHash::Md5);
}

bool otherInstanceRunning()
{
  // for tests on a copy with its own instance name, next to a real MO2
  static const bool ignore = qEnvironmentVariableIsSet("MO2_VFS_REUSE_IGNORE_OTHERS");
  if (ignore) {
    return false;
  }

  const DWORD self = GetCurrentProcessId();
  HANDLE snapshot  = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return true;
  }

  // only a Mod Organizer of this folder shares this VFS instance name; one
  // that cannot be inspected counts as running
  wchar_t ownPath[MAX_PATH * 4] = {};
  DWORD ownSize                 = static_cast<DWORD>(std::size(ownPath));
  const bool haveOwn =
      QueryFullProcessImageNameW(GetCurrentProcess(), 0, ownPath, &ownSize) != FALSE;

  bool found = false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Process32FirstW(snapshot, &entry); more && !found;
       more      = Process32NextW(snapshot, &entry)) {
    if (entry.th32ProcessID == self ||
        _wcsicmp(entry.szExeFile, L"ModOrganizer.exe") != 0) {
      continue;
    }

    found = true;
    if (!haveOwn) {
      continue;
    }

    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
    if (process == nullptr) {
      continue;
    }

    wchar_t path[MAX_PATH * 4] = {};
    DWORD size                 = static_cast<DWORD>(std::size(path));
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
      found = _wcsicmp(path, ownPath) == 0;
    }
    CloseHandle(process);
  }

  CloseHandle(snapshot);
  return found;
}

}  // namespace

void UsvfsConnector::forgetLastMapping()
{
  m_HasLastMapping = false;
  m_LastMapping.clear();
  m_LastFolders.clear();
  checkOtherInstances(false);
}

void UsvfsConnector::checkOtherInstances(bool on)
{
  const auto apply = [this, on] {
    if (on) {
      m_OtherInstanceCheck.start();
    } else {
      m_OtherInstanceCheck.stop();
    }
  };
  if (QThread::currentThread() == thread()) {
    apply();
  } else {
    QMetaObject::invokeMethod(this, apply, Qt::QueuedConnection);
  }
}

void UsvfsConnector::setSkipSettings(const QStringList& suffixes,
                                     const QStringList& directories)
{
  m_SkipSettings = QStringList(suffixes) << QString("/") << directories;
}

void UsvfsConnector::stopSaving()
{
  InterlockedIncrement(&m_BuildsWanted);
}

void UsvfsConnector::saveTree()
{
  if (treeFile().save == nullptr) {
    return;
  }

  std::scoped_lock lock(m_BuildMutex);
  if (!hasTreeToSave() || m_TreeFolder.isEmpty() || m_BuildsWanted != 0 ||
      vfsProcessCount() > 0) {
    return;
  }

  // it is a cache: not worth filling a disk
  if (QStorageInfo(m_TreeFolder).bytesAvailable() < qint64(2) * 1024 * 1024 * 1024) {
    return;
  }

  // the lowest priority for the processor, the memory and the disk
  const bool background =
      SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != FALSE;
  ON_BLOCK_EXIT([background] {
    if (background) {
      SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
  });

  QElapsedTimer timer;
  timer.start();

  std::vector<std::wstring> sources;
  sources.reserve(m_LastMapping.size());
  for (const Mapping& m : m_LastMapping) {
    sources.push_back(QDir::toNativeSeparators(m.source).toStdWString());
  }

  QByteArray info;
  {
    QDataStream out(&info, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_6_5);
    out << TreeInfoVersion << mappingHash(m_LastMapping, m_SkipSettings)
        << static_cast<quint64>(m_TailStart)
        << static_cast<quint64>(m_LastFolders.size());
    for (const MappedFolder& folder : m_LastFolders) {
      // the path without that of its mapping, which it starts with
      const std::wstring& source = sources[folder.mapping];
      out << static_cast<quint32>(folder.mapping)
          << static_cast<quint32>(folder.writeTime.dwLowDateTime)
          << static_cast<quint32>(folder.writeTime.dwHighDateTime);
      writeText(out, folder.path.substr(std::min(source.size(), folder.path.size())));
      out << static_cast<quint32>(folder.names.size());
      for (const std::wstring& name : folder.names) {
        writeText(out, name);
      }
    }
  }
  const QByteArray id = QCryptographicHash::hash(info, QCryptographicHash::Md5);

  const QString tree = QDir::toNativeSeparators(treePath(m_TreeFolder));
  QDir().mkpath(m_TreeFolder);
  if (!treeFile().save(tree.toStdWString().c_str(),
                       reinterpret_cast<const BYTE*>(id.constData()),
                       &m_BuildsWanted)) {
    log::debug("the VFS was not written to the disk");
    return;
  }

  // a program started meanwhile may have changed the tree while it was written
  QSaveFile file(treeInfoPath(m_TreeFolder));
  if (vfsProcessCount() > 0 || !file.open(QIODevice::WriteOnly) ||
      file.write(info) != info.size() || !file.commit()) {
    QFile::remove(tree);
    return;
  }

  m_TreeSaved = true;
  log::debug("VFS written to the disk in {} ms, {} KB", timer.elapsed(),
             (QFileInfo(tree).size() + info.size()) / 1024);
}

QByteArray UsvfsConnector::readSavedMapping(const MappingType& mapping,
                                            size_t tailStart)
{
  if (treeFile().load == nullptr || m_IgnoreSavedTree || m_TreeFolder.isEmpty()) {
    return {};
  }
  QFile file(treeInfoPath(m_TreeFolder));
  if (!file.open(QIODevice::ReadOnly)) {
    return {};
  }
  const QByteArray info = file.readAll();

  QDataStream in(info);
  in.setVersion(QDataStream::Qt_6_5);
  quint32 version = 0;
  QByteArray hash;
  quint64 tail = 0, count = 0;
  in >> version;
  if (version != TreeInfoVersion) {
    return {};
  }
  in >> hash >> tail >> count;
  if (hash != mappingHash(mapping, m_SkipSettings) || tail != tailStart ||
      count > static_cast<quint64>(info.size())) {
    log::debug("the VFS on the disk is the one of another mapping");
    return {};
  }

  std::vector<std::wstring> sources;
  sources.reserve(mapping.size());
  for (const Mapping& m : mapping) {
    sources.push_back(QDir::toNativeSeparators(m.source).toStdWString());
  }

  std::vector<MappedFolder> folders;
  folders.reserve(static_cast<size_t>(count));
  for (quint64 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
    quint32 index = 0, low = 0, high = 0, names = 0;
    in >> index >> low >> high;
    if (index >= sources.size()) {
      return {};
    }
    MappedFolder folder{sources[index] + readText(in), FILETIME{low, high}, index, {}};
    in >> names;
    for (quint32 n = 0; n < names && in.status() == QDataStream::Ok; ++n) {
      folder.names.push_back(readText(in));
    }
    folders.push_back(std::move(folder));
  }
  if (in.status() != QDataStream::Ok || !in.atEnd()) {
    return {};
  }

  m_LastMapping    = mapping;
  m_LastFolders    = std::move(folders);
  m_TailStart      = tailStart;
  m_HasLastMapping = true;
  return QCryptographicHash::hash(info, QCryptographicHash::Md5);
}

void UsvfsConnector::readSettings()
{
  BuildLock lock(*this);
  m_TreeFolder     = Settings::instance().paths().cache();
  m_Overwrite      = QDir::toNativeSeparators(Settings::instance().paths().overwrite());
  m_RefreshThreads = Settings::instance().refreshThreadCount();
}

void UsvfsConnector::buildAhead(
    const MappingType& mapping,
    const std::vector<std::pair<std::wstring, size_t>>& fileCounts)
{
  if (otherInstanceRunning()) {
    log::debug("another Mod Organizer is running, the VFS is not built ahead");
    return;
  }
  log::debug("building the VFS ahead of a launch");
  updateMapping(mapping, &fileCounts);
}

bool UsvfsConnector::buildsAside()
{
  // looked up rather than imported: the official usvfs has no such export
  static const bool aside = GetProcAddress(GetModuleHandleW(L"usvfs_x64.dll"),
                                           "usvfsPublishMappings") != nullptr;
  return aside;
}

std::vector<DWORD> UsvfsConnector::vfsProcesses()
{
  size_t count  = 0;
  DWORD* buffer = nullptr;
  if (!::usvfsGetVFSProcessList2(&count, &buffer)) {
    return {};
  }
  const DWORD self = GetCurrentProcessId();
  std::vector<DWORD> others;
  for (size_t i = 0; i < count; ++i) {
    if (buffer[i] != self) {
      others.push_back(buffer[i]);
    }
  }
  std::free(buffer);
  return others;
}

// The time of a folder is read before its entries are listed, so a change made while
// it is walked shows up as a change the next time.
std::vector<UsvfsConnector::MappedFolder>
UsvfsConnector::walkMapping(const std::wstring& source, bool isDirectory, size_t index,
                            bool keepNames, std::wstring* listing, bool* isListed)
{
  std::vector<MappedFolder> folders;
  if (isListed != nullptr) {
    *isListed = false;
  }

  WIN32_FILE_ATTRIBUTE_DATA attributes;
  if (!GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &attributes)) {
    // nothing there yet: something appearing there is a change
    folders.push_back({source, FILETIME{}, index, {}});
    return folders;
  }

  if (!isDirectory) {
    folders.push_back({source, attributes.ftLastWriteTime, index, {}});
    return folders;
  }

  // The time of a folder is asked to the folder itself: the copy the listing of its
  // parent gives can lag behind on NTFS, and the check reads the folder itself.
  std::vector<std::wstring> pending{source};

  while (!pending.empty()) {
    std::wstring folder = std::move(pending.back());
    pending.pop_back();

    MappedFolder recorded{folder, FILETIME{}, index, {}};
    if (folder == source) {
      recorded.writeTime = attributes.ftLastWriteTime;
    } else if (WIN32_FILE_ATTRIBUTE_DATA a;
               GetFileAttributesExW(folder.c_str(), GetFileExInfoStandard, &a)) {
      recorded.writeTime = a.ftLastWriteTime;
    }

    // the path of the folder relative to the source, as the listing gives it
    const std::wstring prefix = listing == nullptr || folder.size() <= source.size()
                                    ? std::wstring()
                                    : folder.substr(source.size() + 1) + L"\\";

    const bool isRead = forEachEntry(folder, [&](const WIN32_FIND_DATAW& data) {
      const bool isFolder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      if (isFolder) {
        pending.push_back(folder + L"\\" + data.cFileName);
      }
      if (keepNames) {
        recorded.names.push_back(lowerCase(data.cFileName));
      }
      if (listing != nullptr) {
        listing->append(prefix);
        listing->append(data.cFileName);
        if (isFolder) {
          listing->push_back(L'\\');
        }
        listing->push_back(L'\0');
      }
    });
    if (!isRead) {
      // a folder that could not be read, as one too deep for MAX_PATH: usvfs reads the
      // whole mapping itself
      listing = nullptr;
    }
    std::sort(recorded.names.begin(), recorded.names.end());
    folders.push_back(std::move(recorded));
  }

  if (listing != nullptr && isListed != nullptr) {
    listing->push_back(L'\0');
    *isListed = true;
  }

  return folders;
}

void UsvfsConnector::recordFolders(const MappingType& mapping, size_t from)
{
  std::erase_if(m_LastFolders, [from](const MappedFolder& f) {
    return f.mapping >= from;
  });

  for (size_t i = from; i < mapping.size(); ++i) {
    auto folders =
        walkMapping(QDir::toNativeSeparators(mapping[i].source).toStdWString(),
                    mapping[i].isDirectory, i, i >= m_TailStart);
    std::move(folders.begin(), folders.end(), std::back_inserter(m_LastFolders));
  }
}

std::vector<UsvfsConnector::FolderState> UsvfsConnector::folderStates() const
{
  // the folders are checked on several threads: one after the other, the 50,000 folders
  // of a large setup took 370 ms of each launch
  std::vector<FolderState> states(m_LastFolders.size(), Same);
  if (m_LastFolders.empty()) {
    return states;
  }

  const std::size_t threads =
      std::clamp<std::size_t>(static_cast<std::size_t>(m_RefreshThreads), 1, 16);
  const std::size_t chunk = (m_LastFolders.size() + threads - 1) / threads;
  std::vector<std::thread> workers;
  for (std::size_t first = 0; first < m_LastFolders.size(); first += chunk) {
    workers.push_back(MOShared::startSafeThread([this, &states, first, chunk] {
      const std::size_t last = std::min(first + chunk, m_LastFolders.size());
      for (std::size_t i = first; i < last; ++i) {
        const MappedFolder& folder = m_LastFolders[i];
        WIN32_FILE_ATTRIBUTE_DATA attributes;
        const bool exists = GetFileAttributesExW(folder.path.c_str(),
                                                 GetFileExInfoStandard, &attributes);
        if (exists ? sameTime(attributes.ftLastWriteTime, folder.writeTime)
                   : sameTime(FILETIME{}, folder.writeTime)) {
          // the same time, or still missing
          continue;
        }
        states[i] = exists ? Changed : Missing;
      }
    }));
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  return states;
}

UsvfsConnector::Reuse UsvfsConnector::howToReuse(const MappingType& mapping,
                                                 size_t tailStart,
                                                 std::vector<FolderState>& states)
{
  // the reason of every rebuild is logged at info: a rebuild costs seconds a reuse
  // saves
  if (!m_HasLastMapping) {
    log::info(
        "no VFS to reuse (first launch, or another Mod Organizer ran), building it");
    return Reuse::None;
  }

  // Changing the tree where it is would change it under the programs that read it. One
  // that they do not see yet can be changed.
  const bool canRelink = relink() && (relink().unpublished() || vfsProcessCount() == 0);
  const char* const then = canRelink ? "updating" : "rebuilding";

  bool isMappingChanged = false;
  if (tailStart != m_TailStart) {
    log::info("overwrite moved in the mapping (#{} to #{}), {} the VFS", m_TailStart,
              tailStart, then);
    isMappingChanged = true;
  } else if (!sameMapping(mapping, m_LastMapping)) {
    log::info("the mapping changed, {} the VFS: {}", then,
              mappingChange(mapping, m_LastMapping));
    isMappingChanged = true;
  }
  if (isMappingChanged && !canRelink) {
    return Reuse::None;
  }

  if (otherInstanceRunning()) {
    log::info("another Mod Organizer is running, rebuilding the VFS");
    return Reuse::None;
  }

  states = folderStates();

  if (canRelink) {
    const auto changed = std::count_if(states.begin(), states.end(), [](FolderState s) {
      return s != Same;
    });
    if (changed > 0) {
      const auto first = std::find_if(states.begin(), states.end(), [](FolderState s) {
        return s != Same;
      });
      log::info("{} {}{}, updating the VFS",
                QString::fromStdWString(m_LastFolders[first - states.begin()].path),
                *first == Changed ? "changed" : "is gone",
                changed > 1 ? std::format(" with {} other folders", changed - 1)
                            : std::string());
    }
    return isMappingChanged || changed > 0 ? Reuse::Changes : Reuse::All;
  }

  bool changed = false;
  for (std::size_t i = 0; i < m_LastFolders.size(); ++i) {
    const MappedFolder& folder = m_LastFolders[i];
    if (states[i] == Same) {
      continue;
    }
    const bool exists = states[i] == Changed;

    if (folder.mapping < m_TailStart || !exists) {
      log::info("{} {}, rebuilding the VFS", QString::fromStdWString(folder.path),
                exists ? "changed" : "is gone");
      return Reuse::None;
    }

    // a tail folder can only have gained entries
    const std::vector<std::wstring> now = sortedNames(folder.path);
    if (!std::includes(now.begin(), now.end(), folder.names.begin(),
                       folder.names.end())) {
      log::info("entries were removed from {}, rebuilding the VFS",
                QString::fromStdWString(folder.path));
      return Reuse::None;
    }

    changed = true;
  }

  return changed ? Reuse::Tail : Reuse::All;
}

bool UsvfsConnector::relinkChanges(const MappingType& mapping, size_t tailStart,
                                   const std::vector<FolderState>& states)
{
  // more than this is not worth it: linking everything takes seconds at most
  constexpr size_t MaxFolders  = 8000;
  constexpr size_t MaxSources  = 40000;
  constexpr size_t MaxMappings = 500;

  const auto giveUp = [](const std::string& why) {
    log::info("rebuilding the VFS: {}", why);
    return false;
  };

  struct Place
  {
    // the source with the separators of MappedFolder::path
    std::wstring folder;
    // both as they are linked
    std::wstring source;
    std::wstring destination;
    std::wstring key;
  };
  const auto placesOf = [](const MappingType& mappings) {
    std::vector<Place> places;
    places.reserve(mappings.size());
    for (const Mapping& m : mappings) {
      std::wstring destination = m.destination.toStdWString();
      std::wstring key         = treeKey(destination);
      places.push_back({QDir::toNativeSeparators(m.source).toStdWString(),
                        m.source.toStdWString(), std::move(destination),
                        std::move(key)});
    }
    return places;
  };
  const std::vector<Place> places     = placesOf(mapping);
  const std::vector<Place> lastPlaces = placesOf(m_LastMapping);

  // where the mappings of the tree are in the new ones
  std::vector<size_t> newIndex(m_LastMapping.size(), NoPlace);
  std::vector<char> isNew(mapping.size(), 1);
  std::unordered_map<std::wstring, size_t> bySource;
  {
    const auto keyOf = [](const Mapping& m, const Place& p) {
      return lowerCase(p.folder.c_str()) + L'|' + p.key +
             (m.isDirectory ? L'd' : L'f') + (m.createTarget ? L't' : L'-');
    };
    std::unordered_map<std::wstring, size_t> byKey;
    for (size_t i = 0; i < mapping.size(); ++i) {
      if (!byKey.emplace(keyOf(mapping[i], places[i]), i).second) {
        return giveUp("a folder is mapped twice");
      }
      bySource.emplace(lowerCase(places[i].folder.c_str()), i);
    }
    for (size_t i = 0; i < m_LastMapping.size(); ++i) {
      const auto it = byKey.find(keyOf(m_LastMapping[i], lastPlaces[i]));
      if (it != byKey.end() && isNew[it->second]) {
        newIndex[i]       = it->second;
        isNew[it->second] = 0;
      }
    }
  }
  const std::vector<char> isMoved = movedPlaces(newIndex);

  size_t mappingChanges = std::count(isNew.begin(), isNew.end(), 1);
  for (size_t i = 0; i < newIndex.size(); ++i) {
    const bool isGone = newIndex[i] == NoPlace;
    if (isGone || isMoved[i]) {
      ++mappingChanges;
      if (!m_LastMapping[i].isDirectory) {
        return giveUp("a mapped file changed");
      }
    }
    if (!isGone && (i < m_TailStart) != (newIndex[i] < tailStart)) {
      return giveUp("a mapping went to the other side of overwrite");
    }
  }
  if (mappingChanges > MaxMappings) {
    return giveUp(std::format("{} mappings changed", mappingChanges));
  }

  // the virtual folders to link again, by their key: the order has the parents first
  struct Target
  {
    std::wstring destination;
    // indexes in folders
    std::vector<size_t> sources;
  };
  std::map<std::wstring, Target> targets;

  const QStringList skipped =
      m_SkipSettings.mid(m_SkipSettings.indexOf(QString("/")) + 1);
  const auto isSkipped = [&skipped](std::wstring_view relative) {
    if (skipped.isEmpty()) {
      return false;
    }
    for (const QString& part :
         QString::fromWCharArray(relative.data(),
                                 static_cast<qsizetype>(relative.size()))
             .split('\\', Qt::SkipEmptyParts)) {
      if (skipped.contains(part, Qt::CaseInsensitive)) {
        return true;
      }
    }
    return false;
  };

  // relative is empty or starts with a separator
  const auto touch = [&](const Place& place, std::wstring_view relative) {
    if (isSkipped(relative)) {
      return;
    }
    std::wstring key = place.key + treeKey(relative);
    if (!targets.contains(key)) {
      targets.emplace(std::move(key),
                      Target{place.destination + std::wstring(relative), {}});
    }
  };
  const auto relativeTo = [](const Place& place, const std::wstring& path) {
    return std::wstring_view(path).substr(std::min(place.folder.size(), path.size()));
  };
  const auto parentOf = [](std::wstring_view relative) {
    return relative.substr(0, relative.find_last_of(L'\\'));
  };

  std::vector<MappedFolder> folders;
  folders.reserve(m_LastFolders.size());
  std::vector<std::wstring> forgotten;
  std::vector<size_t> changedFiles;
  // indexes in folders
  std::vector<size_t> changed;

  for (size_t i = 0; i < m_LastFolders.size(); ++i) {
    MappedFolder& folder = m_LastFolders[i];
    const size_t last    = folder.mapping;
    const Place& place   = lastPlaces[last];
    const auto relative  = relativeTo(place, folder.path);

    if (newIndex[last] == NoPlace) {
      touch(place, relative);
      if (relative.empty() && !bySource.contains(lowerCase(folder.path.c_str()))) {
        forgotten.push_back(place.source);
      }
      continue;
    }

    if (!m_LastMapping[last].isDirectory) {
      if (states[i] != Same) {
        WIN32_FILE_ATTRIBUTE_DATA attributes;
        folder.writeTime = GetFileAttributesExW(folder.path.c_str(),
                                                GetFileExInfoStandard, &attributes)
                               ? attributes.ftLastWriteTime
                               : FILETIME{};
        changedFiles.push_back(newIndex[last]);
      }
      folder.mapping = newIndex[last];
      folders.push_back(std::move(folder));
      continue;
    }

    if (relative.empty() && states[i] != Same &&
        (states[i] == Missing || sameTime(folder.writeTime, FILETIME{}))) {
      return giveUp(std::format("{} {}", MOShared::ToString(folder.path, true),
                                states[i] == Missing ? "is gone" : "is new"));
    }

    if (isMoved[last]) {
      touch(place, relative);
    }
    if (states[i] == Missing) {
      touch(place, relative);
      touch(place, parentOf(relative));
      forgotten.push_back(place.source + std::wstring(relative));
      continue;
    }
    if (states[i] == Changed) {
      touch(place, relative);
      changed.push_back(folders.size());
    }
    folder.mapping = newIndex[last];
    folders.push_back(std::move(folder));
  }

  const auto addWalked = [&](std::vector<MappedFolder> walked) {
    for (MappedFolder& folder : walked) {
      const Place& place = places[folder.mapping];
      touch(place, relativeTo(place, folder.path));
      folders.push_back(std::move(folder));
    }
  };

  // the folders that appeared in the changed ones
  if (!changed.empty()) {
    std::unordered_set<size_t> mappings;
    for (const size_t i : changed) {
      mappings.insert(folders[i].mapping);
    }
    std::unordered_set<std::wstring> known;
    for (const MappedFolder& folder : folders) {
      if (mappings.contains(folder.mapping)) {
        known.insert(lowerCase(folder.path.c_str()));
      }
    }

    for (const size_t i : changed) {
      if (targets.size() > MaxFolders) {
        break;
      }
      const std::wstring path = folders[i].path;
      const size_t index      = folders[i].mapping;
      // the time before the entries, as walkMapping
      WIN32_FILE_ATTRIBUTE_DATA attributes;
      std::vector<std::wstring> names, newFolders;
      if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes) ||
          !forEachEntry(path, [&](const WIN32_FIND_DATAW& data) {
            if (index >= tailStart) {
              names.push_back(lowerCase(data.cFileName));
            }
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
              std::wstring child = path + L"\\" + data.cFileName;
              if (!known.contains(lowerCase(child.c_str()))) {
                newFolders.push_back(std::move(child));
              }
            }
          })) {
        return giveUp(
            std::format("{} could not be read", MOShared::ToString(path, true)));
      }
      std::sort(names.begin(), names.end());
      folders[i].writeTime = attributes.ftLastWriteTime;
      folders[i].names     = std::move(names);
      for (const std::wstring& folder : newFolders) {
        addWalked(walkMapping(folder, true, index, index >= tailStart));
      }
    }
  }

  for (size_t i = 0; i < mapping.size(); ++i) {
    if (!isNew[i] || targets.size() > MaxFolders) {
      continue;
    }
    if (!mapping[i].isDirectory) {
      return giveUp("a mapped file is new");
    }
    auto walked = walkMapping(places[i].folder, true, i, i >= tailStart);
    if (walked.empty() || sameTime(walked.front().writeTime, FILETIME{})) {
      return giveUp(
          std::format("{} is not there", MOShared::ToString(places[i].folder, true)));
    }
    addWalked(std::move(walked));
  }

  if (targets.size() > MaxFolders) {
    return giveUp(std::format("more than {} folders changed", MaxFolders));
  }

  // A mapping that leads into a folder linked again puts entries there that are in none
  // of its sources
  std::unordered_set<std::wstring> destinations;
  for (size_t i = 0; i < mapping.size(); ++i) {
    if (!destinations.insert(places[i].key).second && mapping[i].isDirectory) {
      continue;
    }
    std::wstring parent = places[i].key;
    for (size_t at = parent.rfind(L'\\'); at != std::wstring::npos;
         at        = parent.rfind(L'\\')) {
      parent.resize(at);
      if (targets.contains(parent)) {
        return giveUp(std::format("{} is mapped into a folder that changed",
                                  MOShared::ToString(places[i].folder, true)));
      }
    }
  }

  // the sources of each
  size_t sourceCount = 0;
  if (!targets.empty()) {
    std::wstring key;
    for (size_t i = 0; i < folders.size(); ++i) {
      const size_t index = folders[i].mapping;
      if (!mapping[index].isDirectory) {
        continue;
      }
      key = places[index].key;
      key += treeKey(relativeTo(places[index], folders[i].path));
      const auto it = targets.find(key);
      if (it != targets.end()) {
        it->second.sources.push_back(i);
        ++sourceCount;
      }
    }
  }
  if (sourceCount > MaxSources) {
    return giveUp(std::format("{} folders to read again", sourceCount));
  }

  struct Source
  {
    size_t folder;
    std::wstring path;
    std::wstring listing;
    bool isRead = false;
  };
  std::vector<Source> sources;
  sources.reserve(sourceCount);
  for (auto& [key, target] : targets) {
    // in the order they are linked; a mapping has a folder once
    std::sort(target.sources.begin(), target.sources.end(), [&](size_t a, size_t b) {
      return folders[a].mapping < folders[b].mapping;
    });
    for (size_t& i : target.sources) {
      const Place& place = places[folders[i].mapping];
      sources.push_back(
          {i, place.source + std::wstring(relativeTo(place, folders[i].path)), {}});
      i = sources.size() - 1;
    }
  }

  {
    std::atomic<size_t> next = 0;
    const auto readSources   = [&] {
      for (size_t i = next++; i < sources.size(); i = next++) {
        Source& source             = sources[i];
        const MappedFolder& folder = folders[source.folder];
        source.isRead = forEachEntry(folder.path, [&](const WIN32_FIND_DATAW& data) {
          source.listing += data.cFileName;
          if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            source.listing.push_back(L'\\');
          }
          source.listing.push_back(L'\0');
        });
        // a mapped folder that is not there gives nothing, as when it is linked; below
        // one, or with a long path, it is a folder that cannot be read
        source.isRead =
            source.isRead || (sameTime(folder.writeTime, FILETIME{}) &&
                              folder.path == places[folder.mapping].folder &&
                              folder.path.size() < MAX_PATH - 2);
        source.listing.push_back(L'\0');
      }
    };
    const size_t threadCount = std::min<size_t>(
        std::clamp(std::thread::hardware_concurrency(), 2u, 8u), sources.size() / 16);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < threadCount; ++i) {
      threads.push_back(MOShared::startSafeThread(readSources));
    }
    readSources();
    for (std::thread& thread : threads) {
      thread.join();
    }
  }
  for (const Source& source : sources) {
    if (!source.isRead) {
      return giveUp(
          std::format("{} could not be read", MOShared::ToString(source.path, true)));
    }
  }

  // from here on the tree changes
  for (const std::wstring& source : forgotten) {
    relink().forget(source.c_str());
  }

  std::vector<DirectorySource> given;
  for (const auto& [key, target] : targets) {
    if (target.sources.empty()) {
      // gone with its entry in its parent, linked before it
      const auto at = key.rfind(L'\\');
      if (at == std::wstring::npos || !targets.contains(key.substr(0, at))) {
        return giveUp("nothing is mapped to a folder any more");
      }
      continue;
    }
    given.clear();
    for (const size_t i : target.sources) {
      const Mapping& m = mapping[folders[sources[i].folder].mapping];
      given.push_back(
          {sources[i].path.c_str(),
           (m.createTarget ? LINKFLAG_CREATETARGET : 0u) | LINKFLAG_RECURSIVE,
           sources[i].listing.c_str()});
    }
    if (!relink().directory(target.destination.c_str(), given.data(), given.size())) {
      const DWORD error = GetLastError();
      return giveUp(std::format("{} could not be updated ({})",
                                MOShared::ToString(target.destination, true), error));
    }
  }

  for (const size_t i : changedFiles) {
    // the program that wrote the file can have changed its link; the last mapping that
    // leads to it wins
    for (size_t j = i + 1; j < mapping.size(); ++j) {
      if (places[i].key == places[j].key ||
          places[i].key.starts_with(places[j].key + L'\\')) {
        return giveUp("a mapped file is mapped over");
      }
    }
    usvfsVirtualLinkFile(places[i].source.c_str(), places[i].destination.c_str(), 0);
  }

  log::debug("{} virtual folders linked again from {} folders, {} mappings changed",
             targets.size(), sources.size(), mappingChanges);

  m_LastFolders    = std::move(folders);
  m_LastMapping    = mapping;
  m_TailStart      = tailStart;
  m_TreeSaved      = false;
  m_HasLastMapping = true;
  checkOtherInstances(true);
  return true;
}

void UsvfsConnector::linkMappings(const MappingType& mapping, size_t from,
                                  bool showProgress, WalkResults* walked)
{
  // the status bar shows where the build is; a build on the main thread also shows a
  // window that can cancel it
  const bool onMainThread = QThread::currentThread() == thread();
  std::unique_ptr<QProgressDialog> progress;
  if (showProgress && onMainThread) {
    progress = std::make_unique<QProgressDialog>(qApp->activeWindow());
    progress->setLabelText(tr("Preparing vfs"));
    progress->setMaximum(static_cast<int>(mapping.size() - from));
    progress->show();
  }
  m_BuildTotal = mapping.size() - from;
  m_BuildDone  = 0;
  ON_BLOCK_EXIT([this] {
    m_BuildTotal = 0;
    m_BuildDone  = 0;
  });

  // the window is kept alive every 50 ms rather than every 10 mappings: ten large
  // mods, or a wait for the walk, held it up to a second
  QElapsedTimer sinceEvents;
  sinceEvents.start();
  const auto keepAlive = [&sinceEvents, onMainThread] {
    if (onMainThread && sinceEvents.elapsed() >= 50) {
      QCoreApplication::processEvents();
      sinceEvents.restart();
    }
  };

  int value = 0;
  for (size_t i = from; i < mapping.size(); ++i) {
    const Mapping& map = mapping[i];

    if (progress) {
      if (progress->wasCanceled()) {
        usvfsClearVirtualMappings();
        forgetLastMapping();
        throw UsvfsConnectorException("VFS mapping canceled by user");
      }
      progress->setValue(value);
    }
    ++value;
    m_BuildDone = static_cast<size_t>(value);
    keepAlive();

    // Once every mapping is walked, the tree is given the room what is left to link
    // needs: usvfs otherwise doubles it, copying it whole, each time it is full, and
    // the last doublings of a large setup took a third of the linking.
    if (walked != nullptr && walked->reservedAt < 0 && linkReserve() != nullptr &&
        walked->finished.load() == mapping.size()) {
      size_t entries = 0, chars = 0;
      for (size_t j = i; j < mapping.size(); ++j) {
        entries += walked->entries[j];
        chars += walked->chars[j];
      }
      linkReserve()(entries, chars);
      walked->reservedAt = static_cast<std::ptrdiff_t>(i);
    }

    // the folders of a mapping are noted before it is linked
    if (walked != nullptr && !walked->done[i].load()) {
      const auto waitStart = std::chrono::steady_clock::now();
      while (!walked->done[i].load()) {
        keepAlive();
        // a short wait, so that the window is not left for long
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      walked->waitTime += std::chrono::steady_clock::now() - waitStart;
    }
    const auto linkStart = std::chrono::steady_clock::now();
    ON_BLOCK_EXIT([&] {
      if (walked != nullptr) {
        walked->linkTime += std::chrono::steady_clock::now() - linkStart;
      }
    });

    const unsigned int flags =
        (map.createTarget ? LINKFLAG_CREATETARGET : 0) | LINKFLAG_RECURSIVE;
    if (map.isDirectory && walked != nullptr && walked->isListed[i] &&
        linkDirectoryListing() != nullptr) {
      // what the walk read, rather than usvfs reading it all again
      linkDirectoryListing()(map.source.toStdWString().c_str(),
                             map.destination.toStdWString().c_str(), flags,
                             walked->listings[i].c_str());
      std::wstring().swap(walked->listings[i]);
    } else if (map.isDirectory) {
      usvfsVirtualLinkDirectoryStatic(map.source.toStdWString().c_str(),
                                      map.destination.toStdWString().c_str(), flags);
    } else {
      usvfsVirtualLinkFile(map.source.toStdWString().c_str(),
                           map.destination.toStdWString().c_str(), 0);
    }
  }
}

std::string UsvfsConnector::dumpTree()
{
  // only the check of a reused tree needs it, and the import library has only what the
  // official exe uses
  using CreateVFSDump   = BOOL(WINAPI*)(LPSTR, size_t*);
  const auto createDump = reinterpret_cast<CreateVFSDump>(
      GetProcAddress(GetModuleHandleW(L"usvfs_x64.dll"), "usvfsCreateVFSDump"));
  if (createDump == nullptr) {
    return {};
  }

  size_t size = 0;
  createDump(nullptr, &size);
  std::string dump(size + 1, '\0');
  size = dump.size();
  createDump(dump.data(), &size);
  dump.resize(strnlen(dump.data(), dump.size()));
  return dump;
}

void UsvfsConnector::updateMapping(
    const MappingType& mapping,
    const std::vector<std::pair<std::wstring, size_t>>* fileCounts)
{
  const auto start        = std::chrono::high_resolution_clock::now();
  const auto msSinceStart = [&start] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::high_resolution_clock::now() - start)
        .count();
  };

  static const bool verify = qEnvironmentVariableIsSet("MO2_VERIFY_VFS_REUSE");

  BuildLock lock(*this);
  if (QThread::currentThread() == thread()) {
    readSettings();
  }

  // the overwrite mapping and everything after it make the tail
  const QString& overwrite = m_Overwrite;
  size_t tailStart         = mapping.size();
  for (size_t i = 0; i < mapping.size(); ++i) {
    if (mapping[i].source.compare(overwrite, Qt::CaseInsensitive) == 0) {
      tailStart = i;
      break;
    }
  }

  // the tree of the last session, when nothing it was built from changed since
  QByteArray savedTree;
  if (!m_HasLastMapping) {
    savedTree = readSavedMapping(mapping, tailStart);
  }

  std::vector<FolderState> states;
  Reuse reuse = howToReuse(mapping, tailStart, states);

  // Relinking the tail adds to the tree the running programs read. A usvfs that builds
  // aside builds a new tree for them instead, which they move to at the next launch.
  if (reuse == Reuse::Tail && buildsAside()) {
    if (const size_t running = vfsProcessCount(); running > 0) {
      log::info("{} program(s) run in the VFS, rebuilding it aside rather than "
                "relinking the overwrite",
                running);
      reuse = Reuse::None;
    }
  }

  if (reuse != Reuse::None && !savedTree.isEmpty()) {
    const auto checked = msSinceStart();
    if (treeFile().load(
            QDir::toNativeSeparators(treePath(m_TreeFolder)).toStdWString().c_str(),
            reinterpret_cast<const BYTE*>(savedTree.constData()))) {
      log::info("VFS of the last session read from the disk in {} ms, its {} folders "
                "checked in {} ms",
                msSinceStart() - checked, m_LastFolders.size(), checked);
      m_TreeSaved = true;
      checkOtherInstances(true);
    } else {
      log::info("the VFS of the last session could not be read, building it");
      reuse = Reuse::None;
    }
  }

  if (reuse == Reuse::Changes && !relinkChanges(mapping, tailStart, states)) {
    reuse = Reuse::None;
  }

  if (reuse != Reuse::None) {
    if (reuse == Reuse::Tail) {
      // noted first, as for a full build
      recordFolders(mapping, m_TailStart);
      linkMappings(mapping, m_TailStart, false);
    }

    if (reuse == Reuse::Changes) {
      log::info("VFS updated in {} ms", msSinceStart());
    } else {
      log::info("VFS reused{} in {} ms",
                reuse == Reuse::Tail ? ", overwrite relinked" : "", msSinceStart());
    }

    if (!verify) {
      return;
    }

    const std::string reused = dumpTree();
    forgetLastMapping();
    m_IgnoreSavedTree = true;
    updateMapping(mapping);
    m_IgnoreSavedTree = false;
    if (dumpTree() != reused) {
      log::error("vfs reuse: the reused tree differs from a new one");
    } else {
      log::info("vfs reuse: the reused tree is the same as a new one");
    }
    return;
  }

  log::debug("Updating VFS mappings...");

  forgetLastMapping();
  m_TailStart = tailStart;

  // The folders are noted on other threads while usvfs links; linking a mapping waits
  // until its folders are noted, so a change made meanwhile shows up as a change the
  // next time. The walk also lists what each directory mapping holds, which usvfs then
  // links from rather than reading the disk again, when its DLL can.
  std::vector<std::wstring> sources;
  sources.reserve(mapping.size());
  for (const Mapping& map : mapping) {
    sources.push_back(QDir::toNativeSeparators(map.source).toStdWString());
  }

  std::vector<std::vector<MappedFolder>> walked(mapping.size());
  WalkResults results;
  results.done = std::make_unique<std::atomic<bool>[]>(mapping.size());
  results.listings.resize(mapping.size());
  results.isListed.assign(mapping.size(), 0);
  results.entries.assign(mapping.size(), 0);
  results.chars.assign(mapping.size(), 0);
  const bool wantListings = linkDirectoryListing() != nullptr;

  std::atomic<size_t> next      = 0;
  std::atomic<bool> stopWalking = false;
  const unsigned walkerCount = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
  std::vector<std::thread> walkers;
  for (unsigned w = 0; w < walkerCount; ++w) {
    walkers.emplace_back([&] {
      for (size_t i = next++; i < mapping.size() && !stopWalking; i = next++) {
        bool isListed = false;
        walked[i] =
            walkMapping(sources[i], mapping[i].isDirectory, i, i >= tailStart,
                        wantListings ? &results.listings[i] : nullptr, &isListed);
        results.isListed[i] = isListed;
        if (isListed) {
          const std::wstring& listing = results.listings[i];
          for (size_t at = 0; at < listing.size() && listing[at] != L'\0';
               at        = listing.find(L'\0', at) + 1) {
            const size_t end = listing.find(L'\0', at);
            ++results.entries[i];
            results.chars[i] += sources[i].size() + 1 + (end - at);
          }
        }
        results.done[i].store(true);
        ++results.finished;
      }
    });
  }

  // the threads use locals: they must be done before leaving, also on a cancel
  ON_BLOCK_EXIT([&]() {
    stopWalking = true;
    for (std::thread& walker : walkers) {
      if (walker.joinable()) {
        walker.join();
      }
    }
  });

  usvfsClearVirtualMappings();

  // The tree is sized before linking from the files the directory structure counts in
  // each mapped folder: the walk only ends with the linking, too late for it. About one
  // folder for eight files, and 64 characters for a path below its mod folder.
  if (fileCounts != nullptr && linkReserve() != nullptr) {
    const auto key = [](std::wstring path) {
      std::replace(path.begin(), path.end(), L'/', L'\\');
      while (!path.empty() && path.back() == L'\\') {
        path.pop_back();
      }
      return lowerCase(path.c_str());
    };

    std::unordered_map<std::wstring, size_t> counts;
    counts.reserve(fileCounts->size());
    for (const auto& [path, count] : *fileCounts) {
      counts.emplace(key(path), count);
    }

    size_t entries = 0, chars = 0;
    for (size_t i = 0; i < mapping.size(); ++i) {
      if (!mapping[i].isDirectory) {
        continue;
      }
      const auto it = counts.find(key(sources[i]));
      if (it != counts.end()) {
        const size_t n = it->second + it->second / 8;
        entries += n;
        chars += n * (sources[i].size() + 1 + 64);
      }
    }

    if (entries > 0) {
      linkReserve()(entries, chars);
      results.reservedAt = 0;
      log::debug("VFS tree reserved for {} entries, {} characters", entries, chars);
    }
  }

  linkMappings(mapping, 0, true, &results);

  for (std::thread& walker : walkers) {
    walker.join();
  }
  for (auto& folders : walked) {
    std::move(folders.begin(), folders.end(), std::back_inserter(m_LastFolders));
  }

  m_LastMapping    = mapping;
  m_TreeSaved      = false;
  m_HasLastMapping = true;

  checkOtherInstances(true);

  const auto listed = std::count(results.isListed.begin(), results.isListed.end(), 1);
  using std::chrono::duration_cast;
  using std::chrono::milliseconds;
  log::info("VFS built from {} mappings ({} from listings) and {} folders in {} ms "
            "(linking {} ms, waiting for the walk {} ms, tree reserved {})",
            mapping.size(), listed, m_LastFolders.size(), msSinceStart(),
            duration_cast<milliseconds>(results.linkTime).count(),
            duration_cast<milliseconds>(results.waitTime).count(),
            results.reservedAt < 0
                ? std::string("never")
                : std::format("before mapping #{}", results.reservedAt));

  // checks only: links everything from the disk again and compares the trees
  static const bool verifyListing = qEnvironmentVariableIsSet("MO2_VERIFY_VFS_LISTING");
  if (verifyListing && listed > 0) {
    const std::string fromListings = dumpTree();
    usvfsClearVirtualMappings();
    linkMappings(mapping, 0, false);
    if (dumpTree() != fromListings) {
      log::error("vfs listing: the tree built from the listings differs from one "
                 "built from the disk");
    } else {
      log::info("vfs listing: the tree built from the listings is the same as one "
                "built from the disk");
    }
  }
}

void UsvfsConnector::updateParams(MOBase::log::Levels logLevel,
                                  env::CoreDumpTypes coreDumpType,
                                  const QString& crashDumpsPath,
                                  std::chrono::seconds spawnDelay,
                                  QString executableBlacklist,
                                  const QStringList& skipFileSuffixes,
                                  const QStringList& skipDirectories)
{
  using namespace std::chrono;

  // a build ahead may run on another thread with the parameters of before
  BuildLock lock(*this);

  // skipped suffixes and folders change what a build links
  forgetLastMapping();
  setSkipSettings(skipFileSuffixes, skipDirectories);

  usvfsParameters* p = usvfsCreateParameters();

  usvfsSetDebugMode(p, FALSE);
  usvfsSetLogLevel(p, toUsvfsLogLevel(logLevel));
  usvfsSetCrashDumpType(p, toUsvfsCrashDumpsType(coreDumpType));
  usvfsSetCrashDumpPath(p, crashDumpsPath.toStdString().c_str());
  usvfsSetProcessDelay(p, duration_cast<milliseconds>(spawnDelay).count());

  usvfsUpdateParameters(p);
  usvfsFreeParameters(p);

  usvfsClearExecutableBlacklist();
  for (auto exec : executableBlacklist.split(";")) {
    std::wstring buf = exec.toStdWString();
    usvfsBlacklistExecutable(buf.data());
  }

  usvfsClearSkipFileSuffixes();
  for (auto& suffix : skipFileSuffixes) {
    if (suffix.isEmpty()) {
      continue;
    }
    std::wstring buf = suffix.toStdWString();
    usvfsAddSkipFileSuffix(buf.data());
  }

  usvfsClearSkipDirectories();
  for (auto& dir : skipDirectories) {
    std::wstring buf = dir.toStdWString();
    usvfsAddSkipDirectory(buf.data());
  }
}

void UsvfsConnector::updateForcedLibraries(
    const QList<MOBase::ExecutableForcedLoadSetting>& forcedLibraries)
{
  usvfsClearLibraryForceLoads();
  for (auto setting : forcedLibraries) {
    if (setting.enabled()) {
      usvfsForceLoadLibrary(setting.process().toStdWString().data(),
                            setting.library().toStdWString().data());
    }
  }
}

std::vector<HANDLE> getRunningUSVFSProcesses()
{
  std::vector<DWORD> pids;

  {
    size_t count  = 0;
    DWORD* buffer = nullptr;
    if (!::usvfsGetVFSProcessList2(&count, &buffer)) {
      log::error("failed to get usvfs process list");
      return {};
    }

    if (buffer) {
      pids.assign(buffer, buffer + count);
      std::free(buffer);
    }
  }

  const auto thisPid = GetCurrentProcessId();
  std::vector<HANDLE> v;

  const auto rights =
      PROCESS_QUERY_LIMITED_INFORMATION |     // exit code, image name, etc.
      SYNCHRONIZE |                           // wait functions
      PROCESS_SET_QUOTA | PROCESS_TERMINATE;  // add to job

  for (auto&& pid : pids) {
    if (pid == thisPid) {
      continue;  // obviously don't wait for MO process
    }

    HANDLE handle = ::OpenProcess(rights, FALSE, pid);

    if (handle == INVALID_HANDLE_VALUE) {
      const auto e = GetLastError();

      log::warn("failed to open usvfs process {}: {}", pid, formatSystemMessage(e));

      continue;
    }

    v.push_back(handle);
  }

  return v;
}
