#include "linkdeployment.h"
#include <log.h>
#include <utility.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QWinEventNotifier>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <Shlobj.h>
#include <tlhelp32.h>

using namespace MOBase;

namespace
{

enum Phase
{
  Idle,
  Listing,
  Linking,
  Removing
};

const wchar_t* const BackupSuffix = L".mo2-linked-backup";

// the largest file copied when it cannot be linked (another drive)
constexpr ULONGLONG MaxCopy = 64ull * 1024 * 1024;

std::wstring native(const QString& path)
{
  std::wstring s = QDir::toNativeSeparators(QDir::cleanPath(path)).toStdWString();
  while (s.size() > 3 && s.back() == L'\\') {
    s.pop_back();
  }
  return s;
}

// for the calls that take paths longer than MAX_PATH
std::wstring longPath(const std::wstring& path)
{
  if (path.starts_with(L"\\\\?\\")) {
    return path;
  }
  if (path.starts_with(L"\\\\")) {
    return L"\\\\?\\UNC\\" + path.substr(2);
  }
  return L"\\\\?\\" + path;
}

std::wstring lower(std::wstring s)
{
  if (!s.empty()) {
    CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
  }
  return s;
}

std::wstring volumeOf(const std::wstring& path)
{
  wchar_t volume[MAX_PATH + 1] = {};
  if (!GetVolumePathNameW(path.c_str(), volume, MAX_PATH)) {
    return {};
  }
  return lower(volume);
}

// calls f(relative path, data) for every entry below folder, folders before what they
// hold; false when a folder that exists could not be listed
template <class F>
bool walk(const std::wstring& folder, F&& f)
{
  bool complete = true;
  std::vector<std::wstring> pending{L""};
  while (!pending.empty()) {
    const std::wstring relative = std::move(pending.back());
    pending.pop_back();
    const std::wstring base = relative.empty() ? folder : folder + L"\\" + relative;
    WIN32_FIND_DATAW data;
    HANDLE find =
        FindFirstFileExW(longPath(base + L"\\*").c_str(), FindExInfoBasic, &data,
                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) {
      const DWORD e = GetLastError();
      if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) {
        log::error("cannot list {}: {}", QString::fromStdWString(base),
                   formatSystemMessage(e));
        complete = false;
      }
      continue;
    }
    do {
      if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) {
        continue;
      }
      const std::wstring path = relative.empty() ? std::wstring(data.cFileName)
                                                 : relative + L"\\" + data.cFileName;
      const bool isFolder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                            (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
      f(path, data, isFolder);
      if (isFolder) {
        pending.push_back(path);
      }
    } while (FindNextFileW(find, &data));
    FindClose(find);
  }
  return complete;
}

// the roots that are not inside another one: a folder below two roots (Data below the
// game folder) is walked once
std::vector<std::wstring> outermost(const std::vector<std::wstring>& roots)
{
  std::vector<std::wstring> result;
  for (const std::wstring& root : roots) {
    const std::wstring key = lower(root);
    bool inside            = false;
    for (const std::wstring& other : roots) {
      const std::wstring o = lower(other);
      if (o != key && key.size() > o.size() && key.starts_with(o) &&
          key[o.size()] == L'\\') {
        inside = true;
        break;
      }
    }
    const bool seen = std::any_of(result.begin(), result.end(), [&](const auto& r) {
      return lower(r) == key;
    });
    if (!inside && !seen) {
      result.push_back(root);
    }
  }
  return result;
}

bool exists(const std::wstring& path)
{
  return GetFileAttributesW(longPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

ULONGLONG fileTime(const FILETIME& t)
{
  return (ULONGLONG(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

ULONGLONG now()
{
  FILETIME t{};
  GetSystemTimeAsFileTime(&t);
  return fileTime(t);
}

// What the file itself holds, read through a handle: a directory entry keeps the times
// it had when its name was made, which a hard link does not update.
struct FileInfo
{
  bool ok = false;
  // 2 or more for a link still shared with its mod file
  DWORD links       = 0;
  ULONGLONG created = 0;
  ULONGLONG written = 0;
};

FileInfo infoOf(const std::wstring& path)
{
  HANDLE h = CreateFileW(
      longPath(path).c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return {};
  }
  BY_HANDLE_FILE_INFORMATION info{};
  const BOOL ok = GetFileInformationByHandle(h, &info);
  CloseHandle(h);
  if (!ok) {
    return {};
  }
  return {true, info.nNumberOfLinks, fileTime(info.ftCreationTime),
          fileTime(info.ftLastWriteTime)};
}

// Removes one name of a file. A read-only attribute belongs to the file, so to the mod
// file too: it is ignored rather than cleared (Windows 10 1809 and later), or cleared
// and set again on the other name.
bool removeName(const std::wstring& path, const std::wstring& otherName = {})
{
  if (DeleteFileW(longPath(path).c_str())) {
    return true;
  }
  if (GetLastError() != ERROR_ACCESS_DENIED) {
    return false;
  }
  const DWORD attributes = GetFileAttributesW(longPath(path).c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES ||
      (attributes & FILE_ATTRIBUTE_READONLY) == 0) {
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
  }

  HANDLE h = CreateFileW(longPath(path).c_str(), DELETE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    // FILE_DISPOSITION_INFO_EX with DELETE, POSIX_SEMANTICS and
    // IGNORE_READONLY_ATTRIBUTE, by value: the SDK declares them for Windows 10 only
    struct
    {
      DWORD flags;
    } disposition{0x1 | 0x2 | 0x10};
    const BOOL ok = SetFileInformationByHandle(
        h, static_cast<FILE_INFO_BY_HANDLE_CLASS>(21 /* FileDispositionInfoEx */),
        &disposition, sizeof(disposition));
    CloseHandle(h);
    if (ok) {
      return true;
    }
  }

  SetFileAttributesW(longPath(path).c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
  if (DeleteFileW(longPath(path).c_str())) {
    if (!otherName.empty()) {
      SetFileAttributesW(longPath(otherName).c_str(), attributes);
    }
    return true;
  }
  const DWORD e = GetLastError();
  SetFileAttributesW(longPath(path).c_str(), attributes);
  SetLastError(e);
  return false;
}

struct Stamp
{
  ULONGLONG size = 0;
  ULONGLONG time = 0;
};

Stamp stampOf(const std::wstring& path)
{
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(longPath(path).c_str(), GetFileExInfoStandard, &data)) {
    return {};
  }
  return {(ULONGLONG(data.nFileSizeHigh) << 32) | data.nFileSizeLow,
          fileTime(data.ftLastWriteTime)};
}

bool operator==(const Stamp& a, const Stamp& b)
{
  return a.size == b.size && a.time == b.time;
}

bool moveReplacing(const std::wstring& from, const std::wstring& to)
{
  const size_t slash = to.find_last_of(L'\\');
  if (slash != std::wstring::npos) {
    SHCreateDirectoryExW(nullptr, to.substr(0, slash).c_str(), nullptr);
  }
  return MoveFileExW(longPath(from).c_str(), longPath(to).c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != FALSE;
}

// the journal: one entry per line, fields split by tabs, UTF-8
class JournalWriter
{
public:
  explicit JournalWriter(const QString& path)
  {
    m_File = CreateFileW(longPath(native(path)).c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                         nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_File == INVALID_HANDLE_VALUE) {
      throw std::runtime_error(QObject::tr("cannot create %1: %2")
                                   .arg(path)
                                   .arg(formatSystemMessage(GetLastError()))
                                   .toStdString());
    }
  }
  ~JournalWriter()
  {
    if (m_File != INVALID_HANDLE_VALUE) {
      write();
      CloseHandle(m_File);
    }
  }

  void add(std::initializer_list<std::wstring> fields)
  {
    std::scoped_lock lock(m_Mutex);
    std::wstring line;
    for (const auto& f : fields) {
      if (!line.empty()) {
        line += L'\t';
      }
      line += f;
    }
    line += L'\n';
    m_Buffer += QString::fromStdWString(line).toUtf8();
  }

  // written to the disk before what the entries announce is done; throws when it
  // cannot be
  void flush()
  {
    if (!write()) {
      throw std::runtime_error(QObject::tr("cannot write the journal of the links: %1")
                                   .arg(formatSystemMessage(GetLastError()))
                                   .toStdString());
    }
  }

  bool write()
  {
    std::scoped_lock lock(m_Mutex);
    bool ok = true;
    if (!m_Buffer.isEmpty()) {
      DWORD written = 0;
      ok = WriteFile(m_File, m_Buffer.constData(), static_cast<DWORD>(m_Buffer.size()),
                     &written, nullptr) &&
           written == static_cast<DWORD>(m_Buffer.size());
      m_Buffer.clear();
    }
    return FlushFileBuffers(m_File) && ok;
  }

private:
  HANDLE m_File = INVALID_HANDLE_VALUE;
  std::mutex m_Mutex;
  QByteArray m_Buffer;
};

struct Journal
{
  // the folders that receive the new files (overwrite): folder of the game, source
  std::vector<std::pair<std::wstring, std::wstring>> targets;
  std::vector<std::wstring> roots;
  // the header is complete: nothing was changed before it was written
  bool listed = false;
  // when the links were made, and when a removal that failed ended: files made between
  // the two were written by the program
  ULONGLONG deployed = 0;
  ULONGLONG ended    = 0;
  std::unordered_set<std::wstring> real;      // lower case
  std::unordered_set<std::wstring> realDirs;  // lower case
  struct FileMap
  {
    std::wstring dest;
    std::wstring source;
    Stamp sourceStamp;
  };
  std::unordered_map<std::wstring, FileMap> fileMaps;          // lower dest
  std::vector<std::pair<std::wstring, std::wstring>> backups;  // dest, backup
  struct Copy
  {
    std::wstring source;
    Stamp stamp;
    Stamp sourceStamp;
  };
  std::unordered_map<std::wstring, Copy> copies;  // lower dest
  // copies started, maybe not finished
  std::unordered_set<std::wstring> copying;  // lower dest
  DWORD pid         = 0;
  ULONGLONG created = 0;

  // the source folder that receives a new file at path, and the path in it; empty
  // when no folder receives it (it stays where the program wrote it, as through the
  // VFS)
  std::wstring targetOf(const std::wstring& path) const
  {
    const std::wstring key                            = lower(path);
    const std::pair<std::wstring, std::wstring>* best = nullptr;
    for (const auto& t : targets) {
      const std::wstring dest = lower(t.first);
      if (key.size() > dest.size() && key.starts_with(dest) &&
          key[dest.size()] == L'\\' &&
          (best == nullptr || dest.size() > best->first.size())) {
        best = &t;
      }
    }
    return best == nullptr ? std::wstring()
                           : best->second + path.substr(best->first.size());
  }
};

bool readJournal(const QString& path, Journal& j)
{
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) {
    return false;
  }
  const QList<QByteArray> lines = file.readAll().split('\n');
  for (const QByteArray& line : lines) {
    const QStringList f = QString::fromUtf8(line).split('\t');
    if (f.size() < 2) {
      continue;
    }
    const QString& kind  = f[0];
    const std::wstring a = f[1].toStdWString();
    if (kind == "target" && f.size() >= 3) {
      j.targets.emplace_back(a, f[2].toStdWString());
    } else if (kind == "listed") {
      j.listed   = true;
      j.deployed = f[1].toULongLong();
    } else if (kind == "ended") {
      j.ended = f[1].toULongLong();
    } else if (kind == "root") {
      j.roots.push_back(a);
    } else if (kind == "real") {
      j.real.insert(lower(a));
    } else if (kind == "realdir") {
      j.realDirs.insert(lower(a));
    } else if (kind == "filemap" && f.size() >= 5) {
      j.fileMaps[lower(a)] = {
          a, f[2].toStdWString(), {f[3].toULongLong(), f[4].toULongLong()}};
    } else if (kind == "backup" && f.size() >= 3) {
      j.backups.emplace_back(a, f[2].toStdWString());
    } else if (kind == "copying") {
      j.copying.insert(lower(a));
    } else if (kind == "copy" && f.size() >= 7) {
      j.copies[lower(a)] = {f[2].toStdWString(),
                            {f[3].toULongLong(), f[4].toULongLong()},
                            {f[5].toULongLong(), f[6].toULongLong()}};
    } else if (kind == "pid" && f.size() >= 3) {
      j.pid     = f[1].toULong();
      j.created = f[2].toULongLong();
    }
  }
  return true;
}

ULONGLONG creationTime(HANDLE process)
{
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) {
    return 0;
  }
  return fileTime(created);
}

// A process started by the program pid that still runs: a launcher that ends once it
// started the tool leaves the links to the tool.
HANDLE runningChild(DWORD pid, ULONGLONG created)
{
  if (pid == 0) {
    return nullptr;
  }
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return nullptr;
  }
  std::vector<DWORD> children;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (entry.th32ParentProcessID == pid && entry.th32ProcessID != pid) {
        children.push_back(entry.th32ProcessID);
      }
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);

  for (DWORD child : children) {
    HANDLE h =
        OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child);
    if (h == nullptr) {
      continue;
    }
    // a process that took a number used by an earlier one started before it
    if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT && creationTime(h) >= created) {
      return h;
    }
    CloseHandle(h);
  }
  return nullptr;
}

// One name per folder that holds links, kept while they are there: a second Mod
// Organizer does not link into the same folders.
HANDLE lockFolder(const std::wstring& folder)
{
  // FNV-1a, the same in every build
  ULONGLONG hash = 14695981039346656037ull;
  for (wchar_t c : lower(folder)) {
    hash = (hash ^ static_cast<ULONGLONG>(c)) * 1099511628211ull;
  }
  wchar_t name[64];
  swprintf_s(name, L"Local\\astral-linked-%016llx", hash);
  HANDLE e = CreateEventW(nullptr, TRUE, FALSE, name);
  if (e != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(e);
    return nullptr;
  }
  return e;
}

template <class F>
void parallelFor(size_t count, F&& f)
{
  const unsigned threads   = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
  std::atomic<size_t> next = 0;
  std::mutex errorMutex;
  std::exception_ptr error;
  std::vector<std::thread> workers;
  for (unsigned t = 0; t < threads; ++t) {
    workers.emplace_back([&] {
      try {
        for (size_t i = next++; i < count; i = next++) {
          f(i);
        }
      } catch (...) {
        std::scoped_lock lock(errorMutex);
        if (!error) {
          error = std::current_exception();
        }
        next = count;
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  if (error) {
    std::rethrow_exception(error);
  }
}

}  // namespace

LinkDeployment::LinkDeployment(QString instanceFolder)
    : m_Journal(QDir(instanceFolder).filePath("linked-deployment.journal")),
      m_Leftovers(QDir(instanceFolder).filePath("linked-leftovers"))
{}

LinkDeployment::~LinkDeployment()
{
  // a removal that runs ends first
  m_Pending.waitForFinished();
  if (m_Process != nullptr) {
    CloseHandle(m_Process);
  }
  unlockFolders();
}

bool LinkDeployment::active() const
{
  return QFileInfo::exists(m_Journal);
}

QString LinkDeployment::progressText() const
{
  switch (m_Phase.load()) {
  case Listing:
    return tr("Listing the files to link");
  case Linking:
    return tr("Linking files %1/%2").arg(m_Done.load()).arg(m_Total.load());
  case Removing:
    return tr("Removing links %1/%2").arg(m_Done.load()).arg(m_Total.load());
  default:
    return {};
  }
}

bool LinkDeployment::lockFolders(const std::vector<std::wstring>& roots)
{
  if (!m_Locks.empty()) {
    return true;
  }
  for (const std::wstring& root : roots) {
    HANDLE lock = lockFolder(root);
    if (lock == nullptr) {
      unlockFolders();
      return false;
    }
    m_Locks.push_back(lock);
  }
  return true;
}

void LinkDeployment::unlockFolders()
{
  for (HANDLE lock : m_Locks) {
    CloseHandle(lock);
  }
  m_Locks.clear();
}

void LinkDeployment::deploy(const MappingType& mapping)
{
  std::scoped_lock lock(m_Mutex);
  if (QFileInfo::exists(m_Journal)) {
    throw std::runtime_error(
        tr("The links of an earlier program are still in place; they are removed when "
           "it ends or at the next start of Mod Organizer.")
            .toStdString());
  }

  m_Phase          = Listing;
  m_Done           = 0;
  m_Total          = 0;
  m_WatchedPid     = 0;
  m_WatchedCreated = 0;
  // before anything is listed: a file made after it was made by the program
  const ULONGLONG deployed = now();

  struct Planned
  {
    std::wstring dest;
    std::wstring source;
    bool isFile;  // a single file mapping
  };
  std::vector<Planned> plan;
  std::unordered_map<std::wstring, size_t> byDest;
  std::unordered_set<std::wstring> folders;  // lower case
  std::vector<std::wstring> folderList;
  std::vector<std::wstring> roots;
  std::vector<std::pair<std::wstring, std::wstring>> targets;
  size_t directories = 0, skipped = 0;

  const auto fail = [this](const QString& message) {
    m_Phase = Idle;
    throw std::runtime_error(message.toStdString());
  };

  const auto put = [&](const std::wstring& dest, const std::wstring& source,
                       bool isFile) {
    const std::wstring key = lower(dest);
    if (auto it = byDest.find(key); it != byDest.end()) {
      plan[it->second] = {dest, source, isFile};
    } else {
      byDest.emplace(key, plan.size());
      plan.push_back({dest, source, isFile});
    }
  };

  for (const Mapping& m : mapping) {
    const std::wstring source = native(m.source);
    const std::wstring dest   = native(m.destination);
    if (m.createTarget && m.isDirectory) {
      // the new files of this folder go to this source, as through the VFS; a later
      // mapping of the same folder wins
      auto it = std::find_if(targets.begin(), targets.end(), [&](const auto& t) {
        return lower(t.first) == lower(dest);
      });
      if (it != targets.end()) {
        it->second = source;
      } else {
        targets.emplace_back(dest, source);
      }
    }
    if (!m.isDirectory) {
      if (exists(source)) {
        put(dest, source, true);
      }
      continue;
    }
    ++directories;
    if (!exists(source)) {
      continue;
    }
    if (volumeOf(source) != volumeOf(dest)) {
      log::warn("not linked, on another drive than {}: {}",
                QString::fromStdWString(dest), QString::fromStdWString(source));
      ++skipped;
      continue;
    }
    if (std::find(roots.begin(), roots.end(), dest) == roots.end()) {
      roots.push_back(dest);
    }
    const bool listed = walk(source, [&](const std::wstring& relative,
                                         const WIN32_FIND_DATAW&, bool isFolder) {
      const std::wstring path = dest + L"\\" + relative;
      if (isFolder) {
        if (folders.insert(lower(path)).second) {
          folderList.push_back(path);
        }
      } else {
        put(path, source + L"\\" + relative, false);
      }
    });
    if (!listed) {
      fail(tr("%1 could not be listed whole, see the log.")
               .arg(QString::fromStdWString(source)));
    }
  }

  if (directories > 0 && skipped * 2 >= directories) {
    fail(tr("The mods are not on the same drive as the game: files can only be linked "
            "on one drive."));
  }
  if (targets.empty()) {
    fail(tr("No folder receives the new files."));
  }

  roots = outermost(roots);
  if (!lockFolders(roots)) {
    fail(tr("Another Mod Organizer runs a program on links in these folders."));
  }

  // what is in the folders before anything changes; a folder that cannot be listed
  // would make its files look new when the links are removed
  Journal before;
  for (const std::wstring& root : roots) {
    const bool listed = walk(root, [&](const std::wstring& relative,
                                       const WIN32_FIND_DATAW&, bool isFolder) {
      const std::wstring key = lower(root + L"\\" + relative);
      (isFolder ? before.realDirs : before.real).insert(key);
    });
    if (!listed) {
      unlockFolders();
      fail(tr("%1 could not be listed whole, see the log.")
               .arg(QString::fromStdWString(root)));
    }
  }

  std::unique_ptr<JournalWriter> journal;
  try {
    journal = std::make_unique<JournalWriter>(m_Journal);
    journal->add({L"astral-linked", L"2"});
    for (const auto& [dest, source] : targets) {
      journal->add({L"target", dest, source});
    }
    for (const auto& root : roots) {
      journal->add({L"root", root});
    }
    for (const auto& path : before.realDirs) {
      journal->add({L"realdir", path});
    }
    for (const auto& path : before.real) {
      journal->add({L"real", path});
    }
    for (const Planned& p : plan) {
      if (p.isFile) {
        const Stamp s = stampOf(p.source);
        journal->add({L"filemap", p.dest, p.source, std::to_wstring(s.size),
                      std::to_wstring(s.time)});
      }
    }
    // the last line of the header: a journal without it changed nothing
    journal->add({L"listed", std::to_wstring(deployed)});
    journal->flush();
  } catch (...) {
    journal.reset();
    QFile::remove(m_Journal);
    unlockFolders();
    m_Phase = Idle;
    throw;
  }

  // from here on, a failure undoes what was done
  std::string failure;
  try {
    // a folder of a mod where the game has a file, or the other way round; a link to
    // another folder would take links that are not found again
    for (const std::wstring& folder : folderList) {
      const DWORD a = GetFileAttributesW(longPath(folder).c_str());
      if (a == INVALID_FILE_ATTRIBUTES) {
        continue;
      }
      if ((a & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        throw std::runtime_error(
            tr("%1 is a folder in a mod and a file in the game folder.")
                .arg(QString::fromStdWString(folder))
                .toStdString());
      }
      if ((a & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw std::runtime_error(
            tr("%1 is a link to another folder; programs that need it cannot run "
               "without the VFS.")
                .arg(QString::fromStdWString(folder))
                .toStdString());
      }
    }

    // the files of the game a mod replaces are moved aside
    for (const Planned& p : plan) {
      if (!exists(p.dest)) {
        continue;
      }
      const DWORD a = GetFileAttributesW(longPath(p.dest).c_str());
      if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        throw std::runtime_error(tr("%1 is a file in a mod and a folder in the game "
                                    "folder.")
                                     .arg(QString::fromStdWString(p.dest))
                                     .toStdString());
      }
      const std::wstring backup = p.dest + BackupSuffix;
      if (exists(backup)) {
        // not noted: it is not from this run, and nothing here may put it back
        throw std::runtime_error(
            tr("cannot move %1 aside: %2 is already there, left by an earlier run. Put "
               "it back or remove it.")
                .arg(QString::fromStdWString(p.dest), QString::fromStdWString(backup))
                .toStdString());
      }
      journal->add({L"backup", p.dest, backup});
      journal->flush();
      if (!MoveFileExW(longPath(p.dest).c_str(), longPath(backup).c_str(), 0)) {
        throw std::runtime_error(tr("cannot move %1 aside: %2")
                                     .arg(QString::fromStdWString(p.dest))
                                     .arg(formatSystemMessage(GetLastError()))
                                     .toStdString());
      }
    }

    // the folders, parents first
    std::sort(folderList.begin(), folderList.end(), [](const auto& a, const auto& b) {
      return a.size() < b.size();
    });
    for (const std::wstring& folder : folderList) {
      if (!CreateDirectoryW(longPath(folder).c_str(), nullptr) &&
          GetLastError() != ERROR_ALREADY_EXISTS) {
        throw std::runtime_error(tr("cannot create %1: %2")
                                     .arg(QString::fromStdWString(folder))
                                     .arg(formatSystemMessage(GetLastError()))
                                     .toStdString());
      }
    }
    for (const Planned& p : plan) {
      if (p.isFile) {
        const size_t slash = p.dest.find_last_of(L'\\');
        SHCreateDirectoryExW(nullptr, p.dest.substr(0, slash).c_str(), nullptr);
      }
    }

    // the links
    m_Phase = Linking;
    m_Total = plan.size();
    std::mutex errorMutex;
    std::string error;
    parallelFor(plan.size(), [&](size_t i) {
      const Planned& p = plan[i];
      if (CreateHardLinkW(longPath(p.dest).c_str(), longPath(p.source).c_str(),
                          nullptr)) {
        ++m_Done;
        return;
      }
      const DWORD e = GetLastError();
      const Stamp s = stampOf(p.source);
      if (e == ERROR_NOT_SAME_DEVICE && p.isFile && s.size <= MaxCopy) {
        // noted before: a copy cut short by a crash is removed, never copied back
        journal->add({L"copying", p.dest});
        journal->flush();
        if (CopyFileW(longPath(p.source).c_str(), longPath(p.dest).c_str(), TRUE)) {
          const Stamp copied = stampOf(p.dest);
          journal->add({L"copy", p.dest, p.source, std::to_wstring(copied.size),
                        std::to_wstring(copied.time), std::to_wstring(s.size),
                        std::to_wstring(s.time)});
          journal->flush();
          ++m_Done;
          return;
        }
      }
      std::scoped_lock l(errorMutex);
      if (error.empty()) {
        error = tr("cannot link %1 to %2: %3")
                    .arg(QString::fromStdWString(p.dest))
                    .arg(QString::fromStdWString(p.source))
                    .arg(formatSystemMessage(e))
                    .toStdString();
      }
    });
    journal->flush();
    if (!error.empty()) {
      throw std::runtime_error(error);
    }
  } catch (const std::exception& e) {
    failure = e.what();
  }

  journal.reset();
  m_Phase = Idle;

  if (!failure.empty()) {
    log::error("linking the files failed, undoing it: {}", failure);
    undeployLocked();
    throw std::runtime_error(failure);
  }

  log::info("{} file(s) linked for a program run without the VFS", plan.size());
  for (const auto& [dest, source] : targets) {
    log::info("new files in {} go to {}", QString::fromStdWString(dest),
              QString::fromStdWString(source));
  }
}

void LinkDeployment::attach(HANDLE process)
{
  HANDLE own = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &own,
                       SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
    log::error("cannot watch the program run on links: {}",
               formatSystemMessage(GetLastError()));
    return;
  }
  follow(own);
}

void LinkDeployment::follow(HANDLE process)
{
  // the program the links are for, so that a later start does not remove them while
  // it runs
  QFile file(m_Journal);
  if (file.open(QIODevice::Append)) {
    file.write(QString("pid\t%1\t%2\n")
                   .arg(GetProcessId(process))
                   .arg(creationTime(process))
                   .toUtf8());
  }
  watch(process);
}

void LinkDeployment::watch(HANDLE process)
{
  if (m_Process != nullptr) {
    delete m_Notifier;
    m_Notifier = nullptr;
    CloseHandle(m_Process);
  }
  m_Process        = process;
  m_WatchedPid     = GetProcessId(process);
  m_WatchedCreated = creationTime(process);
  m_Notifier       = new QWinEventNotifier(process, this);
  connect(m_Notifier, &QWinEventNotifier::activated, this, [this] {
    onProgramEnded();
  });
}

bool LinkDeployment::programEnded() const
{
  return m_Process == nullptr || WaitForSingleObject(m_Process, 0) == WAIT_OBJECT_0;
}

LinkDeployment::Finished LinkDeployment::finish()
{
  if (HANDLE child = runningChild(m_WatchedPid, m_WatchedCreated)) {
    return {child, false};
  }
  return {nullptr, undeploy()};
}

void LinkDeployment::followChild(const Finished& finished)
{
  // found by both the end of the run and the watch of the program
  if (m_Process != nullptr && GetProcessId(m_Process) == GetProcessId(finished.child)) {
    CloseHandle(finished.child);
    return;
  }
  log::info("the program run on links ended and left pid {} running: the links are "
            "removed when it ends",
            GetProcessId(finished.child));
  follow(finished.child);
}

void LinkDeployment::onProgramEnded()
{
  if (m_Notifier != nullptr) {
    m_Notifier->setEnabled(false);
  }
  if (!active() || m_Pending.isRunning()) {
    return;
  }
  auto* watcher = new QFutureWatcher<Finished>(this);
  connect(watcher, &QFutureWatcher<Finished>::finished, this, [this, watcher] {
    watcher->deleteLater();
    const Finished finished = watcher->result();
    if (finished.child != nullptr) {
      followChild(finished);
      return;
    }
    emit undeployed();
  });
  m_Pending = QtConcurrent::run([this] {
    return finish();
  });
  watcher->setFuture(m_Pending);
}

bool LinkDeployment::undeploy()
{
  std::scoped_lock lock(m_Mutex);
  return undeployLocked();
}

bool LinkDeployment::undeployLocked()
{
  if (!QFileInfo::exists(m_Journal)) {
    unlockFolders();
    return true;
  }

  Journal j;
  if (!readJournal(m_Journal, j)) {
    log::error("cannot read {}, the links stay in place", m_Journal);
    return false;
  }
  if (!j.listed) {
    // cut short before anything changed
    log::warn("{} was not finished, nothing was linked", m_Journal);
    QFile::remove(m_Journal);
    unlockFolders();
    return true;
  }

  m_Phase = Removing;
  m_Done  = 0;

  // the files moved aside, and where they were: a link or a file the program wrote
  // is there now
  std::unordered_set<std::wstring> backups, movedAside;
  // Without its backup, what is there is the file of the game itself: the move failed
  // or was cut short, or an earlier removal that failed on something else put it back
  // already. It is never touched.
  std::unordered_set<std::wstring> originals;
  for (const auto& [dest, backup] : j.backups) {
    if (exists(backup)) {
      backups.insert(lower(backup));
      movedAside.insert(lower(dest));
    } else {
      originals.insert(lower(dest));
    }
  }
  const auto wasThere = [&](const std::wstring& key) {
    return j.real.contains(key) && !movedAside.contains(key);
  };

  std::atomic<size_t> removed = 0, written = 0, failed = 0, left = 0, leftovers = 0;

  // the files the run added
  struct Found
  {
    std::wstring path;
    std::wstring relative;  // to its root
    std::wstring root;
  };
  std::vector<Found> files;
  std::vector<std::wstring> dirs;
  for (const std::wstring& root : outermost(j.roots)) {
    const bool listed = walk(root, [&](const std::wstring& relative,
                                       const WIN32_FIND_DATAW&, bool isFolder) {
      const std::wstring path = root + L"\\" + relative;
      const std::wstring key  = lower(path);
      if (isFolder) {
        if (!j.realDirs.contains(key)) {
          dirs.push_back(path);
        }
      } else if (!wasThere(key) && !backups.contains(key) && !originals.contains(key) &&
                 !j.fileMaps.contains(key)) {
        files.push_back({path, relative, root});
      }
    });
    if (!listed) {
      // its links stay, the journal too
      ++failed;
    }
  }
  m_Total = files.size() + j.fileMaps.size();

  // a file changed both by the program and in Mod Organizer: the source keeps the
  // version of Mod Organizer, the program's is put next to it
  const auto keepBeside = [&](const std::wstring& path, const std::wstring& source) {
    const std::wstring beside = source + L".linked-run";
    if (moveReplacing(path, beside)) {
      ++written;
      log::warn("{} was changed by the program and by Mod Organizer while it ran: "
                "the program's version is {}",
                QString::fromStdWString(source), QString::fromStdWString(beside));
    } else {
      ++failed;
    }
  };

  const auto handleCopy = [&](const std::wstring& path, const Journal::Copy& c) {
    if (!exists(path)) {
      return;
    }
    if (!(stampOf(path) == c.stamp)) {
      // changed: the source gets it, as through the VFS, unless it changed too
      if (!(stampOf(c.source) == c.sourceStamp)) {
        keepBeside(path, c.source);
        return;
      }
      if (!CopyFileW(longPath(path).c_str(), longPath(c.source).c_str(), FALSE)) {
        ++failed;
        log::warn("cannot copy {} back to {}", QString::fromStdWString(path),
                  QString::fromStdWString(c.source));
        return;
      }
      ++written;
    }
    SetFileAttributesW(longPath(path).c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(longPath(path).c_str()) ? ++removed : ++failed;
  };

  // a copy cut short: only the copy goes
  const auto handleCopying = [&](const std::wstring& path) {
    if (exists(path)) {
      SetFileAttributesW(longPath(path).c_str(), FILE_ATTRIBUTE_NORMAL);
      DeleteFileW(longPath(path).c_str()) ? ++removed : ++failed;
    }
  };

  const auto newSince = [&](const FileInfo& info) {
    return info.created >= j.deployed || info.written >= j.deployed;
  };

  parallelFor(files.size(), [&](size_t i) {
    const Found& f = files[i];
    ++m_Done;
    const std::wstring key = lower(f.path);
    if (auto c = j.copies.find(key); c != j.copies.end()) {
      handleCopy(f.path, c->second);
      return;
    }
    if (j.copying.contains(key)) {
      handleCopying(f.path);
      return;
    }

    const FileInfo info = infoOf(f.path);
    if (!info.ok) {
      ++failed;
      log::warn("cannot read {}: {}", QString::fromStdWString(f.path),
                formatSystemMessage(GetLastError()));
      return;
    }

    // a link still shared with its mod file: only this name goes
    if (info.links > 1) {
      if (removeName(f.path)) {
        ++removed;
      } else {
        ++failed;
        log::warn("cannot remove the link {}: {}", QString::fromStdWString(f.path),
                  formatSystemMessage(GetLastError()));
      }
      return;
    }

    // made after a removal that failed: not the program's
    if (j.ended != 0 && info.created > j.ended) {
      ++left;
      return;
    }

    if (newSince(info)) {
      // written by the program, as a new file or into a link whose mod file was
      // replaced meanwhile: to the folder that receives the new files
      const std::wstring to = j.targetOf(f.path);
      if (to.empty()) {
        // no folder receives it: it stays, as when the VFS writes there
        ++left;
        log::info("kept where the program wrote it: {}",
                  QString::fromStdWString(f.path));
      } else if (moveReplacing(f.path, to)) {
        ++written;
      } else {
        ++failed;
        log::warn("cannot move {} to {}: {}", QString::fromStdWString(f.path),
                  QString::fromStdWString(to), formatSystemMessage(GetLastError()));
      }
      return;
    }

    // An older file that is not shared: a link whose mod file was replaced or removed
    // while the program ran, or a file put there by something else. It is not deleted
    // but kept apart.
    const std::wstring rootName = f.root.substr(f.root.find_last_of(L'\\') + 1);
    const std::wstring to = native(m_Leftovers) + L"\\" + rootName + L"\\" + f.relative;
    if (moveReplacing(f.path, to)) {
      ++leftovers;
      log::warn("{} is not a link any more and predates the program: moved to {}",
                QString::fromStdWString(f.path), QString::fromStdWString(to));
    } else {
      ++failed;
      log::warn("cannot move {} to {}: {}", QString::fromStdWString(f.path),
                QString::fromStdWString(to), formatSystemMessage(GetLastError()));
    }
  });

  // single files, as profile files
  for (const auto& [key, map] : j.fileMaps) {
    ++m_Done;
    if (originals.contains(key)) {
      continue;
    }
    if (auto c = j.copies.find(key); c != j.copies.end()) {
      handleCopy(map.dest, c->second);
      continue;
    }
    if (j.copying.contains(key)) {
      handleCopying(map.dest);
      continue;
    }
    if (!exists(map.dest) || wasThere(key)) {
      continue;
    }
    const FileInfo info = infoOf(map.dest);
    if (!info.ok) {
      ++failed;
      continue;
    }
    if (info.links > 1) {
      removeName(map.dest, map.source) ? ++removed : ++failed;
      continue;
    }
    const bool sourceKept = stampOf(map.source) == map.sourceStamp;
    if (!newSince(info)) {
      // the link, unchanged, to a source Mod Organizer saved again (a new file)
      if (exists(map.source)) {
        removeName(map.dest) ? ++removed : ++failed;
      } else {
        moveReplacing(map.dest, map.source) ? ++removed : ++failed;
      }
    } else if (sourceKept) {
      // written again by the program: the source gets it, as through the VFS
      moveReplacing(map.dest, map.source) ? ++written : ++failed;
    } else {
      keepBeside(map.dest, map.source);
    }
  }

  // the files moved aside come back where nothing is left in their place
  for (const auto& [dest, backup] : j.backups) {
    if (!exists(backup)) {
      continue;
    }
    if (exists(dest)) {
      const FileInfo info = infoOf(dest);
      if (!(info.ok && info.links > 1 && removeName(dest))) {
        ++failed;
        log::error("{} is still taken, {} stays aside", QString::fromStdWString(dest),
                   QString::fromStdWString(backup));
        continue;
      }
    }
    if (!MoveFileExW(longPath(backup).c_str(), longPath(dest).c_str(), 0)) {
      ++failed;
      log::error("cannot put {} back: {}", QString::fromStdWString(dest),
                 formatSystemMessage(GetLastError()));
    }
  }

  // the folders made for the links, deepest first; one still holding a file stays
  std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
    return a.size() > b.size();
  });
  for (const std::wstring& dir : dirs) {
    RemoveDirectoryW(longPath(dir).c_str());
  }

  m_Phase = Idle;
  log::info("links removed: {} link(s), {} file(s) written by the program kept, {} "
            "left in place, {} moved to {}, {} failure(s)",
            removed.load(), written.load(), left.load(), leftovers.load(), m_Leftovers,
            failed.load());

  if (failed > 0) {
    // kept, so that the next start tries again; what is made from now on is not the
    // program's
    if (j.ended == 0) {
      QFile file(m_Journal);
      if (file.open(QIODevice::Append)) {
        file.write(QString("ended\t%1\n").arg(now()).toUtf8());
      }
    }
    log::error("some links could not be removed, {} is kept to try again at the next "
               "start",
               m_Journal);
    return false;
  }
  if (!QFile::remove(m_Journal)) {
    log::error("cannot remove {}", m_Journal);
    return false;
  }
  m_WatchedPid     = 0;
  m_WatchedCreated = 0;
  unlockFolders();
  return true;
}

void LinkDeployment::recover()
{
  if (!active()) {
    return;
  }
  Journal j;
  if (!readJournal(m_Journal, j)) {
    log::error("cannot read {}, the links stay in place", m_Journal);
    return;
  }
  if (j.listed && !lockFolders(j.roots)) {
    log::warn("another Mod Organizer runs a program on links in these folders, {} is "
              "left to it",
              m_Journal);
    return;
  }
  if (j.pid != 0) {
    HANDLE process =
        OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, j.pid);
    if (process != nullptr) {
      if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
          creationTime(process) == j.created) {
        log::warn("the program run on links ({}) still runs, the links are removed "
                  "when it ends",
                  j.pid);
        watch(process);
        return;
      }
      CloseHandle(process);
    }
    // the programs it started are waited for too
    m_WatchedPid     = j.pid;
    m_WatchedCreated = j.created;
  }
  log::warn("links left by an earlier run are removed");
  onProgramEnded();
}
