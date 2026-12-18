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
// hold
template <class F>
void walk(const std::wstring& folder, F&& f)
{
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

// the number of names of a file: 2 or more for a link still shared with its mod file
DWORD linkCount(const std::wstring& path)
{
  HANDLE h = CreateFileW(longPath(path).c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return 0;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  const BOOL ok = GetFileInformationByHandle(h, &info);
  CloseHandle(h);
  return ok ? info.nNumberOfLinks : 0;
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
          (ULONGLONG(data.ftLastWriteTime.dwHighDateTime) << 32) |
              data.ftLastWriteTime.dwLowDateTime};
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
      flush();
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

  // written to the disk before what the entries announce is done
  void flush()
  {
    std::scoped_lock lock(m_Mutex);
    DWORD written = 0;
    if (!m_Buffer.isEmpty()) {
      WriteFile(m_File, m_Buffer.constData(), static_cast<DWORD>(m_Buffer.size()),
                &written, nullptr);
      m_Buffer.clear();
    }
    FlushFileBuffers(m_File);
  }

private:
  HANDLE m_File = INVALID_HANDLE_VALUE;
  std::mutex m_Mutex;
  QByteArray m_Buffer;
};

struct Journal
{
  std::wstring target;
  std::vector<std::wstring> roots;
  std::unordered_set<std::wstring> real;      // lower case
  std::unordered_set<std::wstring> realDirs;  // lower case
  // lower dest: dest, source
  std::unordered_map<std::wstring, std::pair<std::wstring, std::wstring>> fileMaps;
  std::vector<std::pair<std::wstring, std::wstring>> backups;  // dest, backup
  struct Copy
  {
    std::wstring source;
    Stamp stamp;
  };
  std::unordered_map<std::wstring, Copy> copies;  // lower dest
  DWORD pid         = 0;
  ULONGLONG created = 0;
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
    if (kind == "target") {
      j.target = a;
    } else if (kind == "root") {
      j.roots.push_back(a);
    } else if (kind == "real") {
      j.real.insert(lower(a));
    } else if (kind == "realdir") {
      j.realDirs.insert(lower(a));
    } else if (kind == "filemap" && f.size() >= 3) {
      j.fileMaps[lower(a)] = {a, f[2].toStdWString()};
    } else if (kind == "backup" && f.size() >= 3) {
      j.backups.emplace_back(a, f[2].toStdWString());
    } else if (kind == "copy" && f.size() >= 5) {
      j.copies[lower(a)] = {f[2].toStdWString(),
                            {f[3].toULongLong(), f[4].toULongLong()}};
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
  return (ULONGLONG(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

template <class F>
void parallelFor(size_t count, F&& f)
{
  const unsigned threads   = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
  std::atomic<size_t> next = 0;
  std::vector<std::thread> workers;
  for (unsigned t = 0; t < threads; ++t) {
    workers.emplace_back([&] {
      for (size_t i = next++; i < count; i = next++) {
        f(i);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
}

}  // namespace

LinkDeployment::LinkDeployment(QString instanceFolder)
    : m_Journal(QDir(instanceFolder).filePath("linked-deployment.journal"))
{}

LinkDeployment::~LinkDeployment()
{
  if (m_Process != nullptr) {
    CloseHandle(m_Process);
  }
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

void LinkDeployment::deploy(const MappingType& mapping)
{
  std::scoped_lock lock(m_Mutex);
  if (QFileInfo::exists(m_Journal)) {
    throw std::runtime_error(
        tr("The links of an earlier program are still in place; they are removed when "
           "it ends or at the next start of Mod Organizer.")
            .toStdString());
  }

  m_Phase = Listing;
  m_Done  = 0;
  m_Total = 0;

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
  std::wstring target;
  size_t directories = 0, skipped = 0;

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
      target = source;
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
    walk(source,
         [&](const std::wstring& relative, const WIN32_FIND_DATAW&, bool isFolder) {
           const std::wstring path = dest + L"\\" + relative;
           if (isFolder) {
             if (folders.insert(lower(path)).second) {
               folderList.push_back(path);
             }
           } else {
             put(path, source + L"\\" + relative, false);
           }
         });
  }

  if (directories > 0 && skipped * 2 >= directories) {
    m_Phase = Idle;
    throw std::runtime_error(
        tr("The mods are not on the same drive as the game: files can only be linked "
           "on one drive.")
            .toStdString());
  }
  if (target.empty()) {
    m_Phase = Idle;
    throw std::runtime_error(tr("No folder receives the new files.").toStdString());
  }

  // what is in the folders before anything changes
  roots = outermost(roots);
  Journal before;
  for (const std::wstring& root : roots) {
    walk(root,
         [&](const std::wstring& relative, const WIN32_FIND_DATAW&, bool isFolder) {
           const std::wstring key = lower(root + L"\\" + relative);
           (isFolder ? before.realDirs : before.real).insert(key);
         });
  }

  std::unique_ptr<JournalWriter> journal;
  try {
    journal = std::make_unique<JournalWriter>(m_Journal);
  } catch (...) {
    m_Phase = Idle;
    throw;
  }
  journal->add({L"astral-linked", L"1"});
  journal->add({L"target", target});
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
      journal->add({L"filemap", p.dest, p.source});
    }
  }
  journal->flush();

  // from here on, a failure undoes what was done
  std::string failure;
  try {
    // a folder of a mod where the game has a file, or the other way round
    for (const std::wstring& folder : folderList) {
      const DWORD a = GetFileAttributesW(longPath(folder).c_str());
      if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        throw std::runtime_error(
            tr("%1 is a folder in a mod and a file in the game folder.")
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
        if (CopyFileW(longPath(p.source).c_str(), longPath(p.dest).c_str(), TRUE)) {
          const Stamp copied = stampOf(p.dest);
          journal->add({L"copy", p.dest, p.source, std::to_wstring(copied.size),
                        std::to_wstring(copied.time)});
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

  log::info("{} file(s) linked for a program run without the VFS, new files go to {}",
            plan.size(), QString::fromStdWString(target));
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

  // the program the links are for, so that a later start does not remove them while
  // it runs
  QFile file(m_Journal);
  if (file.open(QIODevice::Append)) {
    file.write(QString("pid\t%1\t%2\n")
                   .arg(GetProcessId(own))
                   .arg(creationTime(own))
                   .toUtf8());
  }

  watch(own);
}

void LinkDeployment::watch(HANDLE process)
{
  if (m_Process != nullptr) {
    delete m_Notifier;
    m_Notifier = nullptr;
    CloseHandle(m_Process);
  }
  m_Process  = process;
  m_Notifier = new QWinEventNotifier(process, this);
  connect(m_Notifier, &QWinEventNotifier::activated, this, [this] {
    onProgramEnded();
  });
}

bool LinkDeployment::programEnded() const
{
  return m_Process == nullptr || WaitForSingleObject(m_Process, 0) == WAIT_OBJECT_0;
}

void LinkDeployment::onProgramEnded()
{
  if (m_Notifier != nullptr) {
    m_Notifier->setEnabled(false);
  }
  if (!active()) {
    return;
  }
  auto* watcher = new QFutureWatcher<bool>(this);
  connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher] {
    watcher->deleteLater();
    emit undeployed();
  });
  watcher->setFuture(QtConcurrent::run([this] {
    return undeploy();
  }));
}

bool LinkDeployment::undeploy()
{
  std::scoped_lock lock(m_Mutex);
  return undeployLocked();
}

bool LinkDeployment::undeployLocked()
{
  if (!QFileInfo::exists(m_Journal)) {
    return true;
  }

  Journal j;
  if (!readJournal(m_Journal, j)) {
    log::error("cannot read {}, the links stay in place", m_Journal);
    return false;
  }
  if (j.target.empty()) {
    log::error("{} names no folder for the new files, the links stay in place",
               m_Journal);
    return false;
  }

  m_Phase = Removing;
  m_Done  = 0;

  // the files moved aside, and where they were: a link or a file the program wrote
  // is there now
  std::unordered_set<std::wstring> backups, movedAside;
  for (const auto& [dest, backup] : j.backups) {
    backups.insert(lower(backup));
    movedAside.insert(lower(dest));
  }
  const auto wasThere = [&](const std::wstring& key) {
    return j.real.contains(key) && !movedAside.contains(key);
  };

  // the files the run added, with the folder that receives them if the program wrote
  // them
  struct Found
  {
    std::wstring path;
    std::wstring relative;
  };
  std::vector<Found> files;
  std::vector<std::wstring> dirs;
  for (const std::wstring& root : outermost(j.roots)) {
    walk(root,
         [&](const std::wstring& relative, const WIN32_FIND_DATAW&, bool isFolder) {
           const std::wstring path = root + L"\\" + relative;
           const std::wstring key  = lower(path);
           if (isFolder) {
             if (!j.realDirs.contains(key)) {
               dirs.push_back(path);
             }
           } else if (!wasThere(key) && !backups.contains(key) &&
                      !j.fileMaps.contains(key)) {
             files.push_back({path, relative});
           }
         });
  }
  m_Total = files.size() + j.fileMaps.size();

  std::atomic<size_t> removed = 0, written = 0, failed = 0;

  const auto handleCopy = [&](const std::wstring& path, const Journal::Copy& c) {
    const Stamp now = stampOf(path);
    if (now.size != c.stamp.size || now.time != c.stamp.time) {
      // changed: the source gets it, as through the VFS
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

  parallelFor(files.size(), [&](size_t i) {
    const Found& f = files[i];
    ++m_Done;
    const std::wstring key = lower(f.path);
    if (auto c = j.copies.find(key); c != j.copies.end()) {
      handleCopy(f.path, c->second);
      return;
    }
    if (linkCount(f.path) > 1) {
      if (DeleteFileW(longPath(f.path).c_str())) {
        ++removed;
      } else {
        ++failed;
        log::warn("cannot remove the link {}: {}", QString::fromStdWString(f.path),
                  formatSystemMessage(GetLastError()));
      }
      return;
    }
    // written by the program
    if (moveReplacing(f.path, j.target + L"\\" + f.relative)) {
      ++written;
    } else {
      ++failed;
      log::warn("cannot move {} to {}: {}", QString::fromStdWString(f.path),
                QString::fromStdWString(j.target), formatSystemMessage(GetLastError()));
    }
  });

  // single files, as profile files
  for (const auto& [key, map] : j.fileMaps) {
    ++m_Done;
    const auto& [dest, source] = map;
    if (auto c = j.copies.find(key); c != j.copies.end()) {
      handleCopy(dest, c->second);
      continue;
    }
    if (!exists(dest) || wasThere(key)) {
      continue;
    }
    if (linkCount(dest) > 1) {
      DeleteFileW(longPath(dest).c_str()) ? ++removed : ++failed;
    } else if (moveReplacing(dest, source)) {
      // written again by the program: the source gets it
      ++written;
    } else {
      ++failed;
    }
  }

  // the files moved aside come back
  for (const auto& [dest, backup] : j.backups) {
    if (!exists(backup)) {
      continue;
    }
    if (exists(dest)) {
      SetFileAttributesW(longPath(dest).c_str(), FILE_ATTRIBUTE_NORMAL);
      DeleteFileW(longPath(dest).c_str());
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
            "failure(s)",
            removed.load(), written.load(), failed.load());

  if (failed > 0) {
    // kept, so that the next start tries again
    log::error("some links could not be removed, {} is kept to try again at the next "
               "start",
               m_Journal);
    return false;
  }
  QFile::remove(m_Journal);
  return true;
}

void LinkDeployment::recover()
{
  if (!active()) {
    return;
  }
  Journal j;
  readJournal(m_Journal, j);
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
  }
  log::warn("links left by an earlier run are removed");
  onProgramEnded();
}
